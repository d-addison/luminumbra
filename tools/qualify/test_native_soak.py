#!/usr/bin/env python3
"""Tests for the full count-only soak family.

The checker functions live on the traversal soak branch. Tests that need them are
skipped, loudly, until that branch is part of the tree; the refusal path and the
plan contract always run.
"""

from __future__ import annotations

import copy
import hashlib
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_batch  # noqa: E402
import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402
import native_soak as soak  # noqa: E402

LANE = "dry-win"
CANDIDATE = "1" * 40
NEEDS_BRANCH = unittest.skipUnless(
    soak.api_available(),
    "SKIPPED: check_soak_drift lacks profile/fixture/check_full/tolerances; "
    "the traversal soak branch is not in this tree, so the count checks did not run")


def plan_for(lane: str = LANE, candidate: str = np_.ZERO_SHA, *, synthetic: bool = True,
             mode: str = "dry", budgets: dict | None = None) -> np_.Plan:
    config = {"lane": lane, "synthetic": True} if synthetic else {"lane": lane}
    inputs = {"schema": np_.INPUTS_SCHEMA, "candidate": candidate,
              "lanes": {lane: {"platform": "windows", "roles": {"client": {"requirement": "required"}}}},
              "families": {soak.FAMILY: config}}
    if budgets:
        inputs["budgets"] = budgets
    return np_.build_plan(inputs, mode=mode, families=(soak.FAMILY,), required_families=())


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class PlanTests(unittest.TestCase):
    def test_one_job_with_the_documented_recipe(self):
        plan = plan_for()
        self.assertEqual([job.id for job in plan.jobs], [f"{LANE}/soak/full"])
        job = plan.jobs[0]
        self.assertEqual((job.role, job.kind, job.issues, job.seed), ("client", "native", (1422,), 424242))
        self.assertEqual(job.timeout_source, soak.TIMEOUT_SOURCE)
        values = {"executable": "C:\\bin\\luminumbra_client_app.exe", "job_dir": "C:\\jobs\\soak",
                  "save_root": "C:\\jobs\\soak\\work\\save", "dir_runtime_root": "C:\\runtime",
                  soak.SCRIPT_NAME: "C:\\inputs\\soak.traversal"}
        argv = proc.expand_argv(job, values)
        options = proc.check_client_argv(argv, "client")
        self.assertEqual(options["--capture-size"], "3440x1440")
        self.assertEqual(options["--perf-profile"], "performance")
        self.assertEqual(options["--render-benchmark-warmup"], "400")
        self.assertEqual(options["--render-benchmark-schema"], "v3")
        self.assertEqual(options["--traversal"], "C:\\inputs\\soak.traversal")
        self.assertIn("--no-menu-backdrop", options)
        for forbidden in ("--allow-software-renderer", "--samples", "--tolerance", "--scenario"):
            self.assertNotIn(forbidden, options)
        self.assertEqual(job.attributes["watch_files"], [soak.SCRIPT_NAME, soak.PROFILE_NAME])
        self.assertEqual(job.attributes["expected"]["renderer"], "NVIDIA GeForce RTX 5070 Ti")
        self.assertEqual({output.path for output in job.outputs}, set(soak.OUTPUTS.values()))
        self.assertTrue(all(output.required for output in job.outputs))

    def test_plan_is_deterministic_and_names_no_local_path(self):
        plan = plan_for()
        text = plan.to_bytes().decode("utf-8")
        for marker in (str(np_.ROOT), "/home/", "/lum/", "/scratch/"):
            self.assertNotIn(marker, text)
        self.assertEqual(plan_for().digest, plan.digest)

    def test_timeout_is_a_deadline_that_a_budget_can_only_shorten(self):
        self.assertEqual(plan_for().jobs[0].timeout_seconds, soak.SOAK_TIMEOUT_SECONDS)
        self.assertEqual(plan_for(budgets={"soak": 600}).jobs[0].timeout_seconds, 600)
        self.assertEqual(plan_for(budgets={"soak": 99999}).jobs[0].timeout_seconds,
                         soak.SOAK_TIMEOUT_SECONDS)

    def test_synthetic_is_refused_in_a_native_plan(self):
        with self.assertRaises(np_.PlanError) as caught:
            plan_for(candidate=CANDIDATE, mode="native")
        self.assertEqual(caught.exception.reason, "synthetic-soak-in-native-plan")

    def test_absent_checker_blocks_the_job_and_never_passes(self):
        family = np_.load_family(soak.FAMILY)  # the module the planner itself uses
        refusal = family.SoakRefusal(soak.MISSING_API, "check_soak_drift lacks profile")
        with mock.patch.object(family, "checker", side_effect=refusal):
            job = plan_for().jobs[0]
            self.assertEqual(job.blocked_reason, soak.MISSING_API)
            document = family.observe(job, {soak.OUTPUTS["capture"]: b"{}"})
            self.assertEqual(family.reduce(None, {job.id: document})["jobs"], {job.id: "blocked"})
            statuses = {entry["name"]: entry["status"] for entry in document["observations"]}
            self.assertEqual(statuses["capture_contract"], "missing")
            self.assertTrue(all(entry["value"] is None for entry in document["observations"]
                                if entry["status"] == "missing"))

    def test_no_capture_is_blocked_not_failed(self):
        job = plan_for().jobs[0]
        document = soak.observe(job, {})
        self.assertTrue(all(entry["status"] == "missing" for entry in document["observations"]
                            if entry["kind"] != "count"))
        self.assertEqual(soak.reduce(None, {job.id: document})["jobs"][job.id], "blocked")

    def test_validate_gets_the_full_request(self):
        job = plan_for().jobs[0]
        args = soak.validation_args(job, Path("script.traversal"))
        self.assertEqual((args.profile, args.width, args.height, args.warmup_frames, args.frames,
                          args.workload_kind, args.qualified_renderer),
                         ("performance", 3440, 1440, 400, 18000, "traversal", "NVIDIA GeForce RTX 5070 Ti"))
        self.assertEqual((args.position, args.reference_capture, args.require_checkpoint), (None, None, False))
        native = plan_for(candidate=CANDIDATE, synthetic=False, mode="native").jobs[0]
        validator = mock.Mock()
        validator.validate.return_value = {"verdict": "PASS", "scope": "x"}
        with mock.patch.object(soak, "_load", return_value=validator):
            record = soak.validation_document(native, {"schema": "x"}, b"script")
        (capture, passed), _ = validator.validate.call_args
        self.assertEqual(capture, {"schema": "x"})
        self.assertEqual((passed.width, passed.height, passed.frames, passed.warmup_frames),
                         (3440, 1440, 18000, 400))
        self.assertEqual(record["measurement"], {"verdict": "PASS", "scope": "x"})
        self.assertFalse(record["synthetic"])
        validator.validate.side_effect = ValueError("--frames mismatch")
        with mock.patch.object(soak, "_load", return_value=validator):
            with self.assertRaises(ValueError):
                soak.validation_document(native, {"schema": "x"}, b"script")

    def test_dry_contract_and_no_process_creation(self):
        inputs, fixtures = native_batch.merged_dry_inputs([soak.FAMILY])
        with np_.no_processes():
            plan = np_.build_plan(inputs, mode="dry", families=(soak.FAMILY,), required_families=())
            report = native_batch.check_dry_contracts(plan, fixtures)
        self.assertTrue(report[soak.FAMILY]["ok"], report)
        if not soak.api_available():
            self.assertEqual(report[soak.FAMILY]["positive"], {})
            self.assertEqual(report[soak.FAMILY]["broken"], {"checker-absent": "blocked"})
        else:
            self.assertEqual(report[soak.FAMILY]["broken"], {
                "absent-capture": "blocked", "changed-capture-byte": "fail", "short-fixture": "fail"})


@NEEDS_BRANCH
class CountTests(unittest.TestCase):
    """test_full_soak_counts_ignore_frame_percentiles and its companions."""

    MIB = soak.MIB

    @classmethod
    def setUpClass(cls) -> None:
        cls.job = plan_for().jobs[0]
        cls.module = soak.checker()
        cls.green = soak.synthetic_capture()
        cls.files = soak.synthetic_files(cls.job, cls.green)

    def states(self, files: dict) -> dict:
        document = soak.observe(self.job, files)
        return {"state": soak.reduce(None, {self.job.id: document})["jobs"][self.job.id],
                "refusals": document["evidence"]["refusals"],
                "report": document["evidence"]["report"],
                "values": {entry["name"]: entry["value"] for entry in document["observations"]}}

    def variant(self, **shape) -> dict:
        return soak.synthetic_files(self.job, soak.synthetic_capture(**shape))

    def test_the_complete_bounded_series_passes(self):
        result = self.states(self.files)
        self.assertEqual(result["state"], "pass", result["refusals"])
        counts = result["report"]["counts"]
        self.assertEqual((counts["ticks"], counts["heap_samples"], counts["required"],
                          counts["evaluated"], counts["findings"], counts["unavailable"]),
                         (18000, 600, 55, 55, [], []))
        self.assertEqual(result["values"]["ticks"], 18000)
        self.assertEqual(result["values"]["series_findings"], 0)
        self.assertFalse(any(name.startswith("series.frame") or name.startswith("series.gpu_frame")
                             for name in result["values"]))

    def test_full_soak_counts_ignore_frame_percentiles(self):
        failing = {}
        # 1. a heap slot missing from one simulation second
        failing["missing-heap-slot"] = self.variant(drop_heap_second=300)
        # 2. a leak confined to the last third (a median over the whole run would hide it)
        failing["last-third-leak"] = self.variant(
            heap=lambda second: 200 * self.MIB + (second - 400) * 2 * self.MIB if second > 400
            else 200 * self.MIB)
        # 3. a strictly rising series far below every absolute and relative tolerance
        failing["monotonic-sub-tolerance"] = self.variant(
            heap=lambda second: 200 * self.MIB + second * 1000)
        # 4. a far tier absent from every row
        failing["missing-tier"] = self.variant(drop_tier=5)
        # 5. the short fixture: its script, its 1800 ticks, run as if it were the full soak
        smoke = (soak.PERF / "fixtures" / "soak-smoke.traversal").read_bytes()
        failing["short-fixture"] = soak.synthetic_files(
            self.job, soak.synthetic_capture(script=smoke.decode("utf-8"), ticks=1800), script=smoke)
        results = {name: self.states(files) for name, files in failing.items()}
        for name, result in results.items():
            self.assertEqual(result["state"], "fail", (name, result["refusals"]))
        self.assertIn("heap sample every simulation second", results["missing-heap-slot"]["refusals"]["soak_complete"])
        self.assertEqual(results["missing-heap-slot"]["values"]["heap_samples"], 599)
        for name in ("last-third-leak", "monotonic-sub-tolerance"):
            report = results[name]["report"]
            self.assertEqual(results[name]["refusals"], {}, name)
            self.assertIn("heap_allocated_bytes", report["counts"]["findings"], name)
            self.assertEqual(results[name]["values"]["series.heap_allocated_bytes"], 0)
        leak = results["last-third-leak"]["report"]["series"]["heap_allocated_bytes"]
        self.assertTrue(leak["drift"])
        rise = results["monotonic-sub-tolerance"]["report"]["series"]["heap_allocated_bytes"]
        self.assertTrue(rise["monotonic"])
        self.assertFalse(rise["drift"], "the rise stays below the absolute and relative tolerance")
        self.assertLess(rise["absolute_growth"], 64 * self.MIB)
        self.assertIn("far.tier5", results["missing-tier"]["refusals"]["soak_complete"])
        self.assertIn("mismatched full traversal", results["short-fixture"]["refusals"]["soak_complete"])
        self.assertEqual(results["short-fixture"]["values"]["ticks"], 1800)
        self.assertIn("script_pinned", results["short-fixture"]["refusals"])
        # The five defects are told apart by their reasons, not just by a failing state.
        reasons = {name: (result["refusals"].get("soak_complete"), tuple(result["report"]["counts"]["findings"])
                          if result["report"] else None) for name, result in results.items()}
        self.assertEqual(len(set(reasons.values())), 4, reasons)
        self.assertNotEqual(results["last-third-leak"]["report"]["series"]["heap_allocated_bytes"],
                            results["monotonic-sub-tolerance"]["report"]["series"]["heap_allocated_bytes"])

    def test_counts_are_identical_under_any_valid_frame_duration(self):
        reference = self.states(self.files)
        durations = {
            "fast": lambda tick: 2.0,
            "slow": lambda tick: 90.0,
            "sawtooth": lambda tick: 5.0 + (tick % 17),
            "doubling": lambda tick: 10.0 * (1 + tick / 9000),
            "hitching": lambda tick: 400.0 if tick % 1000 == 0 else 8.0,
        }
        for name, frame_ms in durations.items():
            result = self.states(self.variant(frame_ms=frame_ms))
            self.assertEqual(result["state"], "pass", (name, result["refusals"]))
            self.assertEqual(canonical(counts_of(result["report"])), canonical(counts_of(reference["report"])), name)
            self.assertNotEqual(result["report"]["capture_sha256"], reference["report"]["capture_sha256"])
            self.assertEqual(result["values"], reference["values"], name)

    def test_only_non_frame_series_are_ever_evaluated(self):
        module = self.module
        names = []
        real = module.evaluate

        def spy(name, entry, limits, percentile=None):
            names.append((name, percentile, entry["kind"]))
            return real(name, entry, limits, percentile)

        with mock.patch.object(module, "evaluate", side_effect=spy), \
                mock.patch.object(module, "make_report", side_effect=AssertionError("percentile projection")):
            self.states(self.files)
        self.assertEqual(len(names), 55)
        self.assertTrue(all(percentile is None and kind != "frame" for _, percentile, kind in names))
        self.assertFalse({"frame_wall_ms", "gpu_frame_ms"} & {name for name, _, _ in names})

    def test_limits_are_the_approved_profile_and_nothing_overrides_them(self):
        report = self.states(self.files)["report"]
        self.assertEqual(report["limits"], self.module.tolerances([], "full"))
        self.assertEqual(report["limits"]["heap_abs"], 67108864)
        with mock.patch.object(self.module, "tolerances", wraps=self.module.tolerances) as spy:
            self.states(self.files)
        self.assertTrue(all(call.args == ([], "full") for call in spy.call_args_list))
        self.assertEqual(self.module.extract.__code__.co_argcount, 2)

    def test_every_sealed_byte_is_bound(self):
        for name in soak.OUTPUTS.values():
            files = dict(self.files)
            files[name] += b" " if name != soak.OUTPUTS["profile"] else b"\n"
            result = self.states(files)
            self.assertEqual(result["state"], "fail", name)
        # A capture whose own counts differ from the sealed report is refused by value.
        other = self.variant(heap=lambda second: 200 * self.MIB + (second % 3) * self.MIB)
        files = dict(self.files, **{soak.OUTPUTS["report"]: other[soak.OUTPUTS["report"]]})
        self.assertEqual(self.states(files)["refusals"].keys(), {"report_sealed"})

    def test_duplicate_keys_and_nonfinite_numbers_are_refused(self):
        for raw in (b'{"schema":1,"schema":2}', b'{"frame_samples":[NaN]}', b"[1]", b"\xef\xbb\xbf{}"):
            files = dict(self.files, **{soak.OUTPUTS["capture"]: raw})
            result = self.states(files)
            self.assertEqual(result["state"], "fail", raw)
            self.assertIn("capture_contract", result["refusals"])

    def test_missing_pinned_inputs_block(self):
        files = {key: value for key, value in self.files.items() if key != soak.OUTPUTS["profile"]}
        self.assertEqual(self.states(files)["state"], "blocked")

    def test_dry_fixtures_tell_pass_from_fail(self):
        fixture = soak.dry_fixtures()
        job = plan_for().jobs[0]
        self.assertEqual(self.states(fixture["files"][job.id])["state"], "pass")
        outcomes = {case["name"]: self.states(case["files"])["state"] for case in fixture["broken"]}
        self.assertEqual(outcomes, {"absent-capture": "blocked", "changed-capture-byte": "fail",
                                    "short-fixture": "fail"})


@NEEDS_BRANCH
class ExecutorTests(unittest.TestCase):
    """The lane side: one process, sealed inputs, a validation and a count report."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="native soak ")
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name).resolve()
        self.client = self.base / "bin" / "luminumbra_client_app"
        self.client.parent.mkdir()
        self.client.write_bytes(b"synthetic client\n")
        self.runtime = self.base / "runtime"
        self.runtime.mkdir()
        self.script = self.base / "inputs" / "soak.traversal"
        self.profile = self.base / "inputs" / "traversal-soak.json"
        self.script.parent.mkdir()
        self.script.write_bytes((soak.PERF / "fixtures" / "soak.traversal").read_bytes())
        self.profile.write_bytes((soak.PERF / "qualification" / "traversal-soak.json").read_bytes())
        self.plan = plan_for("win-ref", CANDIDATE, synthetic=False, mode="native")
        self.job = self.plan.jobs[0]
        self.capture = soak.synthetic_capture()
        self.bindings = proc.Bindings({
            "schema": proc.BINDINGS_SCHEMA, "lock_wait_seconds": 1,
            "executables": {"win-ref/client": str(self.client)},
            "files": {soak.SCRIPT_NAME: str(self.script), soak.PROFILE_NAME: str(self.profile)},
            "directories": {"runtime_root": str(self.runtime)}})
        validator = soak._load("validate_render_capture")
        patch = mock.patch.object(validator, "validate", return_value={"verdict": "PASS", "scope": "stub"})
        self.validate = patch.start()
        self.addCleanup(patch.stop)

    def launcher(self, exit_code: int = 0, write: bool = True):
        seen = {}

        def inner(request):
            seen["argv"] = list(request.argv)
            seen["cwd"] = request.cwd
            seen["save"] = Path(request.job_dir) / "work" / "save"
            options = proc.check_client_argv(request.argv, "client")
            if write:
                Path(options["--render-benchmark"]).write_bytes(
                    soak.json.dumps(self.capture, separators=(",", ":")).encode("utf-8"))
            return proc.ExecResult(exit_code=exit_code)

        inner.seen = seen
        return inner

    def run_it(self, inner, name: str = "batch"):
        executor = soak.SoakExecutor(self.job, self.script, self.profile, inner=inner)
        root = self.base / name
        receipt = proc.run_job(self.plan, self.job, root, "s01", self.bindings, executor)
        return receipt, proc.job_dir(root, self.job.id)

    def test_one_run_seals_and_passes(self):
        inner = self.launcher()
        receipt, directory = self.run_it(inner)
        self.assertEqual((receipt["status"], receipt["reason"]), ("completed", ""))
        argv = inner.seen["argv"]
        self.assertEqual(argv[argv.index("--traversal") + 1], str(self.script))
        self.assertEqual(argv[argv.index("--save-root") + 1], str(inner.seen["save"]))
        self.assertTrue(inner.seen["save"].is_dir())
        self.assertEqual(argv[argv.index("--runtime-root") + 1], str(self.runtime))
        paths = {artifact["path"] for artifact in receipt["artifacts"]}
        self.assertLessEqual(set(soak.OUTPUTS.values()), paths)
        files = {output.path: (directory / output.path).read_bytes() for output in self.job.outputs}
        document = soak.observe(self.job, files)
        self.assertEqual(soak.reduce(None, {self.job.id: document})["jobs"][self.job.id], "pass",
                         document["evidence"]["refusals"])
        (capture, args), _ = self.validate.call_args
        self.assertEqual((args.frames, args.width, args.qualified_renderer),
                         (18000, 3440, "NVIDIA GeForce RTX 5070 Ti"))
        self.assertEqual(Path(args.traversal).name, soak.SCRIPT_NAME)

    def test_a_second_attempt_is_refused_before_launch(self):
        inner = self.launcher()
        self.run_it(inner)
        again = self.launcher()
        with self.assertRaises(proc.ClaimError):
            self.run_it(again, "batch")
        self.assertEqual(again.seen, {})

    def test_a_failed_process_is_blocked_by_missing_evidence_not_passed(self):
        receipt, directory = self.run_it(self.launcher(exit_code=3))
        self.assertEqual(receipt["status"], "failed")
        files = {output.path: (directory / output.path).read_bytes() for output in self.job.outputs
                 if (directory / output.path).is_file()}
        self.assertNotIn(soak.OUTPUTS["validation"], files)
        document = soak.observe(self.job, files)
        self.assertEqual(soak.reduce(None, {self.job.id: document})["jobs"][self.job.id], "blocked")

    def test_a_rejected_capture_is_sealed_as_a_failed_validation(self):
        self.validate.side_effect = ValueError("--frames mismatch: actual=17999, expected=18000")
        receipt, directory = self.run_it(self.launcher())
        files = {output.path: (directory / output.path).read_bytes() for output in self.job.outputs
                 if (directory / output.path).is_file()}
        self.assertIn(b"FAIL", files[soak.OUTPUTS["validation"]])
        document = soak.observe(self.job, files)
        self.assertEqual(soak.reduce(None, {self.job.id: document})["jobs"][self.job.id], "fail")
        self.assertIn("capture_contract", document["evidence"]["refusals"])


def counts_of(report: dict) -> dict:
    """Every count result: the report without the digest of the bytes it was read from."""
    return {key: value for key, value in report.items() if key != "capture_sha256"}


def canonical(value) -> bytes:
    return np_.canonical_bytes(value)


if __name__ == "__main__":
    unittest.main()
