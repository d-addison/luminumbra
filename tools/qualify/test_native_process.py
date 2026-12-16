#!/usr/bin/env python3
"""Process contract tests for the native evidence batch (claim, run, seal)."""

from __future__ import annotations

import dataclasses
import hashlib
import os
import stat
import sys
import tempfile
import types
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402
from native_plan import Job, OutputSpec, Recipe  # noqa: E402

FAMILY = "proc_test"
LANE = "lane-a"
CANDIDATE = "c" * 40
GOOD_CLIENT = ("{executable}", "--hidden-window", "--no-audio", "--auto-create-world")


class FakeExecutor:
    """Records every request and writes the planned output; never starts a process."""

    def __init__(self, exit_code: int = 0, timed_out: bool = False, write_output: bool = True):
        self.requests: list[proc.ExecRequest] = []
        self.exit_code = exit_code
        self.timed_out = timed_out
        self.write_output = write_output

    def __call__(self, request: proc.ExecRequest) -> proc.ExecResult:
        self.requests.append(request)
        request.stdout_path.write_bytes(b"first log line\n")
        request.stderr_path.write_bytes(b"")
        if self.write_output and not self.timed_out:
            (request.job_dir / "result.json").write_bytes(b"{}\n")
        return proc.ExecResult(exit_code=None if self.timed_out else self.exit_code,
                               timed_out=self.timed_out)


def make_job(name: str, role: str = "client", argv=GOOD_CLIENT, depends=(), **attributes) -> Job:
    return Job(id=f"{LANE}/{FAMILY}/{name}", family=FAMILY, issues=(2227,), kind="native",
               role=role, argv=tuple(argv), outputs=(OutputSpec("result", "result.json"),),
               timeout_seconds=60, timeout_source="test fixture", seed_note="not applicable",
               depends=tuple(depends), attributes=attributes)


def install_family(jobs: list[Job]) -> None:
    module = types.ModuleType("proc_test_family")
    module.FAMILY = FAMILY
    module.recipes = lambda inputs: [Recipe(id=FAMILY, family=FAMILY, issues=(2227,),
                                            jobs=tuple(jobs))]
    module.observe = lambda job, files: {}
    module.reduce = lambda plan, observations: {"jobs": {}}
    module.dry_fixtures = lambda: {}
    np_.register_family(FAMILY, module)


class World:
    """A temp batch root with one pinned fake client executable (a path with spaces)."""

    def __init__(self, test: unittest.TestCase, jobs: list[Job], mode: str = "native"):
        self.tmp = Path(tempfile.mkdtemp(prefix="native proc "))
        test.addCleanup(self._remove)
        bin_dir = self.tmp / "build dir" / "bin"
        bin_dir.mkdir(parents=True)
        self.exe = bin_dir / "luminumbra_client_app"
        self.exe.write_bytes(b"client build one\n")
        self.digest = hashlib.sha256(self.exe.read_bytes()).hexdigest()
        self.stale = self.tmp / "stale output"
        self.root = self.tmp / "batch root"
        install_family(jobs)
        test.addCleanup(np_._FAMILY_CACHE.pop, FAMILY, None)
        inputs = {
            "schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE,
            "lanes": {LANE: {"platform": "linux", "roles": {
                "client": {"requirement": "required", "sha256": self.digest},
                "python": {"requirement": "required"}}}},
            "families": {FAMILY: {}},
        }
        self.plan = np_.build_plan(inputs, mode=mode, families=(FAMILY,), required_families=(FAMILY,))
        self.bindings = proc.Bindings({
            "schema": proc.BINDINGS_SCHEMA, "lock_wait_seconds": 1,
            "executables": {f"{LANE}/client": str(self.exe), f"{LANE}/python": sys.executable},
            "directories": {"stale": str(self.stale)}})

    def _remove(self) -> None:
        import shutil
        shutil.rmtree(self.tmp, ignore_errors=True)

    def receipt(self, job: Job) -> dict:
        return np_.loads_strict((proc.job_dir(self.root, job.id) / "receipt.json").read_bytes())


class ClientArgvTests(unittest.TestCase):
    LINUX = "/opt/lum build/bin/luminumbra_client_app"
    WINDOWS = "C:\\Program Files\\Lum Build\\luminumbra_client_app.exe"
    BAD = {
        "missing-no-audio": ["--hidden-window"],
        "missing-hidden-window": ["--no-audio"],
        "window-mode-override": ["--hidden-window", "--no-audio", "--window-mode", "windowed"],
                "audio-enabled": ["--hidden-window", "--no-audio", "--enable-audio"],
        "duplicate-option": ["--hidden-window", "--no-audio", "--hidden-window"],
        "malformed-flag-value": ["--hidden-window=1", "--no-audio"],
        "scenario-on-shipping-client": ["--hidden-window", "--no-audio", "--scenario", "storm_reload_smoke"],
        "help-probe": ["--help"],
        "stray-positional": ["--hidden-window", "--no-audio", "extra"],
        "missing-option-value": ["--hidden-window", "--no-audio", "--seed"],
    }

    def test_inline_window_mode_is_also_an_override(self):
        with self.assertRaises(proc.ArgvError) as caught:
            proc.check_client_argv(["{executable}", "--hidden-window", "--no-audio", "--window-mode=windowed"])
        self.assertEqual(caught.exception.reason, "window-mode-override")

    def test_good_argv_on_both_path_styles(self):
        for executable in (self.LINUX, self.WINDOWS, "{executable}"):
            options = proc.check_client_argv([executable, "--hidden-window", "--no-audio", "--seed", "7"])
            self.assertIn("--hidden-window", options)
            self.assertEqual(options["--seed"], "7")

    def test_each_violation_has_its_own_reason(self):
        for reason, tail in self.BAD.items():
            for executable in (self.LINUX, self.WINDOWS):
                with self.subTest(reason=reason, executable=executable[:3]):
                    with self.assertRaises(proc.ArgvError) as caught:
                        proc.check_client_argv([executable, *tail])
                    self.assertEqual(caught.exception.reason, reason)

    def test_shell_strings_and_wrong_binaries_are_refused(self):
        with self.assertRaises(proc.ArgvError):
            proc.check_client_argv("luminumbra_client_app --hidden-window --no-audio")
        with self.assertRaises(proc.ArgvError):
            proc.check_client_argv(["luminumbra_server", "--hidden-window", "--no-audio"])

    def test_qa_client_needs_a_planned_scenario(self):
        ok = [self.LINUX.replace("client_app", "client_qa_app"), "--hidden-window", "--no-audio"]
        with self.assertRaises(proc.ArgvError):
            proc.check_client_argv(ok, "client_qa")
        proc.check_client_argv(ok + ["--scenario", "farlod_horizon_smoke"], "client_qa")
        with self.assertRaises(proc.ArgvError):
            proc.check_client_argv(ok + ["--scenario", "anything_else"], "client_qa")

    def test_plan_refuses_a_bad_client_argv(self):
        bad = make_job("bad", argv=("{executable}", "--hidden-window"))
        install_family([bad])
        self.addCleanup(np_._FAMILY_CACHE.pop, FAMILY, None)
        inputs = {"schema": np_.INPUTS_SCHEMA, "candidate": CANDIDATE,
                  "lanes": {LANE: {"platform": "linux",
                                   "roles": {"client": {"requirement": "required"}}}},
                  "families": {FAMILY: {}}}
        with self.assertRaises(np_.PlanError) as caught:
            np_.build_plan(inputs, families=(FAMILY,), required_families=(FAMILY,))
        self.assertEqual(caught.exception.reason, "client-argv-contract")


class ProcessContractTests(unittest.TestCase):
    def test_hidden_headless_contract_and_single_attempt(self):
        base = make_job("base")

        # Each violation is sealed blocked and never reaches the executor.
        refused = {name: dataclasses.replace(base, id=f"{LANE}/{FAMILY}/{name}", argv=("{executable}", *tail))
                   for name, tail in {
                       "no-audio-suppression": ("--hidden-window",),
                       "visible-override": ("--hidden-window", "--no-audio", "--window-mode", "windowed"),
                       "audio-on": ("--hidden-window", "--no-audio", "--enable-audio"),
                   }.items()}
        world = World(self, [base])
        for name, job in refused.items():
            with self.subTest(case=name):
                executor = FakeExecutor()
                receipt = proc.run_job(world.plan, job, world.root, "s01", world.bindings, executor)
                self.assertEqual(receipt["status"], "blocked")
                self.assertTrue(receipt["reason"].startswith("argv-refused:"), receipt["reason"])
                self.assertEqual(executor.requests, [])

        stale = dataclasses.replace(base, id=f"{LANE}/{FAMILY}/stale",
                                    attributes={"fresh_paths": ["{dir_stale}"]})
        world.stale.write_bytes(b"left over from an earlier run")
        executor = FakeExecutor()
        receipt = proc.run_job(world.plan, stale, world.root, "s01", world.bindings, executor)
        self.assertEqual((receipt["status"], receipt["reason"]), ("blocked", "stale-output"))
        self.assertEqual(executor.requests, [])

        # A changed executable is refused and quarantines the lane.
        world.exe.write_bytes(b"client build two\n")
        executor = FakeExecutor()
        receipt = proc.run_job(world.plan, base, world.root, "s01", world.bindings, executor)
        self.assertEqual((receipt["status"], receipt["reason"]), ("blocked", "executable-drift"))
        self.assertEqual(executor.requests, [])
        self.assertTrue(proc.is_quarantined(world.root, LANE))
        later = dataclasses.replace(base, id=f"{LANE}/{FAMILY}/later")
        receipt = proc.run_job(world.plan, later, world.root, "s01", world.bindings, executor)
        self.assertEqual(receipt["reason"], "lane-quarantined")
        self.assertEqual(executor.requests, [])

        # A clean job in a fresh batch runs and seals exactly once; a second claim never executes.
        clean = World(self, [base])
        executor = FakeExecutor()
        receipt = proc.run_job(clean.plan, base, clean.root, "s01", clean.bindings, executor)
        self.assertEqual(receipt["status"], "completed")
        self.assertEqual(len(executor.requests), 1)
        argv = list(executor.requests[0].argv)
        self.assertEqual(argv.count("--hidden-window"), 1)
        self.assertEqual(argv.count("--no-audio"), 1)
        self.assertIn(" ", argv[0])
        self.assertFalse(os.stat(proc.job_dir(clean.root, base.id) / "receipt.json").st_mode & stat.S_IWUSR
                         and os.name != "nt")
        proc.replay_receipt(clean.receipt(base))
        command = clean.receipt(base)["commands"][0]
        self.assertEqual(command["argv"], list(base.argv))
        self.assertEqual(command["expanded_sha256"], np_.canonical_digest(argv))
        self.assertNotIn(str(clean.tmp), np_.canonical_bytes(clean.receipt(base)).decode("utf-8"))
        with self.assertRaises(proc.ClaimError):
            proc.run_job(clean.plan, base, clean.root, "s01", clean.bindings, executor)
        with self.assertRaises(proc.ClaimError):
            proc.seal(proc.job_dir(clean.root, base.id), clean.receipt(base))
        self.assertEqual(len(executor.requests), 1)

    def test_timeout_keeps_first_log_and_blocks_dependents(self):
        first = make_job("first")
        second = make_job("second", depends=[first.id])
        world = World(self, [first, second])
        executor = FakeExecutor(timed_out=True)
        statuses = proc.run_lane(world.plan, LANE, "s01", world.root, world.bindings, executor)
        self.assertEqual(statuses, {first.id: "timeout", second.id: "blocked"})
        self.assertEqual(len(executor.requests), 1)
        receipt = world.receipt(first)
        self.assertTrue(receipt["timed_out"])
        log = [item for item in receipt["artifacts"] if item["path"] == "stdout.log"][0]
        self.assertEqual(log["sha256"], hashlib.sha256(b"first log line\n").hexdigest())
        self.assertTrue(world.receipt(second)["reason"].startswith("dependency-not-completed"))

    def test_a_stepped_job_gives_each_step_its_own_timeout_and_names_the_one_that_expired(self):
        def steps(*names):
            return [{"name": name, "argv": [*GOOD_CLIENT[:-1], "--seed", str(index)],
                     "timeout_seconds": 60} for index, name in enumerate(names[:-1])] + [
                {"name": names[-1], "argv": list(GOOD_CLIENT), "timeout_seconds": 60}]

        class StallOn(FakeExecutor):
            def __init__(self, stalled: str):
                super().__init__()
                self.stalled = stalled

            def __call__(self, request):
                self.timed_out = request.stdout_path.name == f"stdout.{self.stalled}.log"
                return super().__call__(request)

        # Negative input first: a stalled middle step times out alone, is named, and the
        # steps after it never start; the job keeps its id.
        job = make_job("stepped", steps=steps("reset", "boot", "verdict"))
        world = World(self, [job])
        executor = StallOn("boot")
        statuses = proc.run_lane(world.plan, LANE, "s01", world.root, world.bindings, executor)
        self.assertEqual(statuses, {job.id: "timeout"})
        receipt = world.receipt(job)
        self.assertEqual((receipt["job"], receipt["reason"]), (job.id, "timeout:boot"))
        self.assertEqual([request.timeout_seconds for request in executor.requests], [60, 60])
        self.assertEqual([command["argv"][-1] for command in receipt["commands"]], ["0", "1"])
        logs = {item["path"] for item in receipt["artifacts"] if item["role"] == "log"}
        self.assertEqual(logs, {"stdout.reset.log", "stderr.reset.log",
                                "stdout.boot.log", "stderr.boot.log"})
        # Then the passing case: three steps of sixty seconds each run in order, one process
        # each, past what one sixty-second job budget could hold.
        job = make_job("stepped", steps=steps("reset", "boot", "verdict"))
        world = World(self, [job])
        executor = FakeExecutor()
        statuses = proc.run_lane(world.plan, LANE, "s01", world.root, world.bindings, executor)
        self.assertEqual(statuses, {job.id: "completed"})
        self.assertEqual([request.timeout_seconds for request in executor.requests], [60, 60, 60])
        self.assertEqual(executor.requests[-1].argv[1:], GOOD_CLIENT[1:])
        self.assertEqual(len(world.receipt(job)["commands"]), 3)

    def test_abandoned_attempt_is_sealed_interrupted_and_never_rerun(self):
        job = make_job("one")
        world = World(self, [job])
        proc.open_batch(world.root, world.plan)
        proc.claim(world.root, world.plan, job, "s01")
        executor = FakeExecutor()
        statuses = proc.run_lane(world.plan, LANE, "s01", world.root, world.bindings, executor)
        self.assertEqual(statuses, {job.id: "interrupted"})
        self.assertEqual(executor.requests, [])

    def test_dry_plan_never_reaches_a_process_api(self):
        job = make_job("dry")
        world = World(self, [job], mode="dry")
        with np_.no_processes():
            receipt = proc.run_job(world.plan, job, world.root, "s01", world.bindings)
            self.assertEqual(receipt["reason"], "dry-plan-cannot-execute")
            with self.assertRaises(np_.ProcessCreationProhibited):
                proc.SubprocessExecutor()(proc.ExecRequest(
                    argv=(sys.executable, "-c", "pass"), cwd=str(world.tmp), environment={},
                    timeout_seconds=5, job_dir=world.tmp, stdout_path=world.tmp / "o",
                    stderr_path=world.tmp / "e", role="python"))
        self.assertEqual(receipt["class"], "dry")

    def test_missing_required_output_fails(self):
        job = make_job("quiet")
        world = World(self, [job])
        receipt = proc.run_job(world.plan, job, world.root, "s01", world.bindings,
                               FakeExecutor(write_output=False))
        self.assertEqual((receipt["status"], receipt["reason"]), ("failed", "missing-required-output"))

    def test_second_gpu_holder_is_refused_by_the_lock(self):
        job = make_job("locked")
        world = World(self, [job])
        gpu = world.root / "locks" / "gpu.lock"
        executor = FakeExecutor()
        with proc.gpu_lock(gpu, 1):
            receipt = proc.run_job(world.plan, job, world.root, "s01", world.bindings, executor)
        self.assertEqual(receipt["status"], "blocked")
        self.assertTrue(receipt["reason"].startswith("lock-timeout"))
        self.assertEqual(executor.requests, [])

    def test_nested_dump_collector_is_refused(self):
        with tempfile.TemporaryDirectory() as raw:
            with proc.dump_lock(Path(raw) / "a.lock", 1):
                with self.assertRaises(proc.NestedDumpCollector):
                    with proc.dump_lock(Path(raw) / "b.lock", 1):
                        pass
            with proc.dump_lock(Path(raw) / "a.lock", 1):
                pass


class SubprocessExecutorTests(unittest.TestCase):
    """Runs the real executor against the host interpreter, never a client binary."""

    def run_python(self, code: str, timeout: int = 60, limit: int | None = None):
        job = make_job("py", role="python", argv=("{executable}", "-c", code))
        world = World(self, [job])
        if limit is not None:
            original = proc.MAX_LOG_BYTES
            proc.MAX_LOG_BYTES = limit
            self.addCleanup(setattr, proc, "MAX_LOG_BYTES", original)
        job = dataclasses.replace(job, timeout_seconds=timeout)
        receipt = proc.run_job(world.plan, job, world.root, "s01", world.bindings)
        return world, job, receipt

    def test_exit_code_is_preserved(self):
        _, _, receipt = self.run_python("import sys; sys.exit(3)")
        self.assertEqual((receipt["status"], receipt["exit_code"]), ("failed", 3))

    def test_logs_are_bounded(self):
        _, _, receipt = self.run_python("print('x' * 100000)", limit=1000)
        log = [item for item in receipt["artifacts"] if item["path"] == "stdout.log"][0]
        self.assertEqual(log["length"], 1000)
        self.assertTrue(receipt["validator"]["stdout_truncated"])

    def test_timeout_is_bounded_and_keeps_output(self):
        _, _, receipt = self.run_python(
            "import sys, time; print('started', flush=True); time.sleep(120)", timeout=1)
        self.assertEqual(receipt["status"], "timeout")
        self.assertTrue(receipt["timed_out"])
        log = [item for item in receipt["artifacts"] if item["path"] == "stdout.log"][0]
        self.assertGreater(log["length"], 0)


if __name__ == "__main__":
    unittest.main()
