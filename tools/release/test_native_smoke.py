#!/usr/bin/env python3
"""Offline native-smoke regressions; every launched client is a Python fixture."""

import contextlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import native_smoke as smoke
import validate_release_gates as gates


COMMIT = "0123456789abcdef0123456789abcdef01234567"
VERSION = "9.8.7"


def sweep_verdict(version=VERSION, commit=COMMIT):
    return {"schema": gates.VERDICT_SCHEMA, "verdict": "pass", "engine_version": version,
            "git_sha": commit[:12], "frames": 97, "mode": "timelapse", "rules_revision": 1,
            "checks": [{"id": key, "measured": 0, "limit": 1, "status": "pass", "detail": ""}
                       for key in sorted(gates.VERDICT_REQUIRED_CHECK_IDS["timelapse"])],
            "frame_records": [{"simulation_tick": i * 60, "sun_elevation_degrees": -90 + i * 180 / 96,
                               "anomalous": False} for i in range(97)]}


def smoke_record(version=VERSION, commit=COMMIT):
    identity = {"version": version, "numeric": version.split("-")[0], "git_sha": commit[:12]}
    report = {"schema": gates.SMOKE_SCHEMA, "gate": gates.GATE_IDS[-1], "version": version,
              "commit": commit, "result": "pass", "failure": "", "time_budget_seconds": 1500,
              "elapsed_ms": 40, "client": {"name": "fixture.py", "sha256": "a" * 64, "size": 123,
                                            **identity}, "steps": []}
    raw = json.dumps(sweep_verdict(version, commit))
    for index, name in enumerate(gates.SMOKE_STEP_IDS):
        evidence = smoke.empty_evidence(index)
        evidence["shutdown"] = {"schema": "luminumbra.shutdown.v1", "complete": True, "jobs_drained": True}
        if index == 0:
            evidence.update(menu_captured=True, version_json=json.dumps(identity))
        elif index == 1:
            evidence["verdict_json"] = raw
        else:
            evidence["phase"] = {"schema": gates.SMOKE_PHASE_SCHEMA, "phase": "save" if index == 2 else "load",
                                 "world_hash": "a" * 16}
            if index == 2:
                evidence["phase"]["edited_chunk_ids"] = ["123"]
        report["steps"].append({"id": name, "status": "pass", "failure": "", "exit_code": 0,
                                "duration_ms": 10, "timeout_seconds": 360, "clean_quit": True, "evidence": evidence})
    report["frames"] = gates.smoke_frames(gates.smoke_frame_records(raw.encode()), smoke.hashlib.sha256(raw.encode()).hexdigest())
    return report


FAKE = r'''
import json, os, signal, sys, time
from pathlib import Path
args = sys.argv[1:]
def arg(key):
    return args[args.index(key) + 1]
def write(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value), encoding="utf-8")
config = json.loads(Path(__file__).with_suffix(".json").read_text())
mode = config.get("mode", "pass")
if "--version-json" in args:
    if mode == "identity-hang":
        time.sleep(10)
    if mode == "identity-nonzero":
        sys.exit(7)
    if mode == "identity-abnormal":
        if os.name == "nt":
            os._exit(-1073741819)
        os.kill(os.getpid(), signal.SIGTERM)
    if mode == "identity-invalid":
        print('{')
        sys.exit(0)
    print(json.dumps({"version": "9.8.7-dev+0123456789ab", "numeric": "9.8.7", "git_sha": "0123456789ab"}))
    sys.exit(0)
artifact = Path(arg("--runtime-artifact-dir"))
step = artifact.parent.name
write(artifact / "argv.json", {"argv": args, "moon": os.environ.get("LUMIN_MOON"),
    "diagnostics": os.environ.get("LUMIN_CAPTURE_DIAGNOSTICS"), "visual": os.environ.get("LUMINUMBRA_VISUAL_SWEEP")})
if step == config.get("target", "boot-menu"):
    if mode == "hang":
        time.sleep(10)
    if mode == "crash":
        write(Path(arg("--crash-dir")) / "crash.dmp", {})
        sys.exit(7)
    if mode == "abnormal":
        if os.name == "nt":
            os._exit(-1073741819)
        os.kill(os.getpid(), signal.SIGTERM)
    if mode == "crash-zero":
        write(Path(arg("--crash-dir")) / "crash.dmp", {})
    if mode == "nonzero-exit":
        sys.exit(7)
write(artifact / "shutdown.json", {"schema": "luminumbra.shutdown.v1", "complete": mode != "unclean-shutdown", "jobs_drained": True})
if mode == "partial-shutdown":
    (artifact / "shutdown.json").write_text('{', encoding="utf-8")
if "--ui-screenshot" in args and mode != "missing-menu":
    dest = Path(arg("--ui-screenshot-dir")) / "ui-main_menu.ppm"
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(b"P6\n1 1\n255\nabc")
if "--verdict-out" in args:
    verdict = config["verdict"]
    if mode == "unhealthy-frames":
        verdict["frame_records"][2]["anomalous"] = True
    if mode == "invalid-frames":
        verdict["frame_records"][2]["anomalous"] = 1
    if mode == "short-sweep":
        for frame in verdict["frame_records"]:
            frame["sun_elevation_degrees"] = 1
    if mode == "failed-verdict":
        verdict["verdict"] = "fail"
    if mode == "missing-records":
        del verdict["frame_records"]
    if mode == "wrong-count":
        verdict["frames"] = 96
    if mode == "unordered-ticks":
        verdict["frame_records"][1]["simulation_tick"] = 0
    dest = Path(arg("--verdict-out"))
    if mode == "partial-verdict":
        dest.write_text('{', encoding="utf-8")
    elif mode == "nonfile-verdict":
        dest.mkdir()
    elif mode != "missing-verdict":
        write(dest, verdict)
if "--persistence-phase" in args:
    phase = arg("--persistence-phase")
    if mode == "missing-artifact" and phase == "save":
        sys.exit(0)
    session = Path(arg("--persistence-session-dir"))
    if phase == "save":
        write(session / "marker.json", {"saved": True})
    elif not (session / "marker.json").is_file():
        sys.exit(8)
    if phase == "load":
        saved = json.loads((artifact / "persistence-runtime-roundtrip-phase-save.json").read_text())
        assert saved["edited_chunk_ids"] == ["123"]
    data = {"schema": "luminumbra.persistence_runtime_roundtrip_phase.v1", "phase": phase,
            "world_hash": "b" * 16 if mode == "world-mismatch" and phase == "load" else "a" * 16}
    if phase == "save":
        data["edited_chunk_ids"] = ["123"]
    if mode == "empty-edits" and phase == "save":
        data["edited_chunk_ids"] = []
    if mode == "wrong-phase-schema":
        data["schema"] = "unknown"
    dest = artifact / ("persistence-runtime-roundtrip-phase-" + phase + ".json")
    write(dest, data)
    if mode == "partial-phase":
        dest.write_text('{', encoding="utf-8")
'''


class NativeSmokeTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.client = self.root / "fake client.py"
        self.client.write_text(FAKE, encoding="utf-8")
        self.out = self.root / "smoke out"

    def run_fixture(self, mode="pass", target="boot-menu", **options):
        self.client.with_suffix(".json").write_text(json.dumps({"mode": mode, "target": target,
                                                               "verdict": sweep_verdict()}), encoding="utf-8")
        report = smoke.run_smoke(self.client, VERSION, COMMIT, self.out,
                                 client_launcher=[sys.executable, "-I", "-B"], **options)
        data = (self.out / "smoke.json").read_bytes()
        self.assertEqual(json.loads(data), report)
        self.assertEqual(gates.validate_smoke_record(data, "fixture", VERSION, (COMMIT,)), report)
        return report

    def test_all_pass_and_real_flags(self):
        with mock.patch.dict(os.environ, {"LUMIN_CAPTURE_DIAGNOSTICS": "1", "LUMINUMBRA_VISUAL_SWEEP": "1"}):
            report = self.run_fixture()
        self.assertEqual(report["result"], "pass")
        self.assertEqual(report["client"]["version"], VERSION)
        for name in gates.SMOKE_STEP_IDS:
            observation = json.loads((self.out / name / "artifacts" / "argv.json").read_text())
            args = observation["argv"]
            for flag in ("--hidden-window", "--no-audio", "--hang-watchdog-seconds",
                         "--runtime-root", "--save-root", "--crash-dir"):
                self.assertIn(flag, args)
            self.assertEqual("--no-ui" in args, name != "boot-menu")
            self.assertEqual(observation["moon"], "1")
            self.assertIsNone(observation["diagnostics"])
            self.assertIsNone(observation["visual"])
        args = json.loads((self.out / gates.SMOKE_STEP_IDS[1] / "artifacts/argv.json").read_text())["argv"]
        for key, expected in (("--timelapse-frames", "97"), ("--timelapse-daystep", str(1 / 96)),
                              ("--timelapse-tod", "0"), ("--timelapse-ticks", "60"),
                              ("--timelapse-weather", "clear"), ("--readiness-timeout", "120")):
            self.assertEqual(args[args.index(key) + 1], expected)

    def test_named_failures_write_structurally_valid_records_and_skip(self):
        cases = [("crash", "boot-menu", "crash"),
                 ("crash-zero", "boot-menu", "crash"), ("abnormal", "boot-menu", "crash"),
                 ("partial-shutdown", "boot-menu", "unclean-shutdown"), ("nonzero-exit", "boot-menu", "nonzero-exit"),
                 ("unclean-shutdown", "boot-menu", "unclean-shutdown"),
                 ("missing-menu", "boot-menu", "missing-artifact"),
                 ("unhealthy-frames", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("invalid-frames", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("partial-verdict", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("short-sweep", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("missing-verdict", gates.SMOKE_STEP_IDS[1], "unhealthy-frames"),
                 ("missing-artifact", "save", "missing-artifact"),
                 ("world-mismatch", "reload", "world-mismatch")]
        cases.extend((mode, gates.SMOKE_STEP_IDS[1], "unhealthy-frames") for mode in (
            "failed-verdict", "missing-records", "wrong-count", "unordered-ticks", "nonfile-verdict"))
        cases.extend((mode, "save", "missing-artifact") for mode in (
            "empty-edits", "wrong-phase-schema", "partial-phase"))
        cases.extend((("identity-invalid", "boot-menu", "internal-error"),
                      ("identity-nonzero", "boot-menu", "nonzero-exit"),
                      ("identity-abnormal", "boot-menu", "crash")))
        for number, (mode, target, expected) in enumerate(cases):
            with self.subTest(mode=mode):
                self.out = self.root / f"case-{number}"
                report = self.run_fixture(mode, target)
                self.assertEqual(report["result"], expected)
                index = gates.SMOKE_STEP_IDS.index(target)
                self.assertEqual(report["steps"][index]["status"], "fail")
                self.assertTrue(all(step["status"] == "skipped" for step in report["steps"][index + 1:]))

    def test_timeout_kills_fake(self):
        report = self.run_fixture("hang", step_timeout_seconds=0.2)
        self.assertEqual(report["result"], "hang")

    def test_total_budget_exhaustion(self):
        # Force the actual process budget expiry, without depending on startup speed.
        report = self.run_fixture("identity-hang", time_budget_seconds=0.05)
        self.assertEqual(report["result"], "hang")

    def test_exhaustion_before_launch_records_hang(self):
        with mock.patch.object(smoke.time, "monotonic", side_effect=[0, 0, 2, 2, 2, 2, 2]), \
                mock.patch.object(smoke, "invoke", side_effect=AssertionError("must not launch")):
            report = self.run_fixture(time_budget_seconds=1)
        self.assertEqual(report["result"], "hang")
        self.assertIsNone(report["steps"][0]["exit_code"])

    def test_exhaustion_during_hash_records_hang(self):
        with mock.patch.object(smoke.time, "monotonic", side_effect=[0, 401, 401, 401]), \
                mock.patch.object(smoke, "invoke", side_effect=AssertionError("must not launch")):
            report = self.run_fixture(time_budget_seconds=400, step_timeout_seconds=1)
        self.assertEqual(report["result"], "hang")
        self.assertEqual(report["client"]["sha256"], "")

    def test_abnormal_exit_classification_both_platforms(self):
        for code in (-11, 0xC0000005):
            report = smoke_record()
            report["steps"][0]["exit_code"] = code
            self.assertEqual(gates.smoke_step_result(report, 0), "crash")

    def test_internal_error_writes_record(self):
        with mock.patch.object(smoke, "invoke", side_effect=OSError("fixture launch failed")):
            report = self.run_fixture()
        self.assertEqual(report["result"], "internal-error")
        self.assertIn("fixture launch failed", report["steps"][0]["evidence"]["internal_error"])

    def test_output_reuse_refused_and_missing_client_recorded(self):
        self.run_fixture()
        report = self.run_fixture()
        self.assertEqual(report["result"], "internal-error")
        self.assertIn("fresh", report["steps"][0]["evidence"]["internal_error"])
        self.out = self.root / "absent-client-output"
        self.client.unlink()
        report = self.run_fixture()
        self.assertEqual(report["result"], "internal-error")

    def test_registration_covers_native_smoke(self):
        sys.path.insert(0, str(smoke.ROOT / "tools/ci"))
        import ci_paths
        self.assertIn("tools/release/test_native_smoke.py", ci_paths.PYTHON_TESTS)
        self.assertIn("tools/release/native_smoke.py", ci_paths.PYTHON_MODULES)
        self.assertIn("tools/release/native_smoke.py", ci_paths.CI_ENTRYPOINTS)
        self.assertTrue(ci_paths.needs_cpp(".github/workflows/native-smoke.yml"))
        cmake = (smoke.ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('NAME NativeSmokeScriptContract', cmake)
        self.assertIn('"${CMAKE_CURRENT_SOURCE_DIR}/release/test_native_smoke.py"', cmake)

    def test_artifact_reader_refuses_nonfiles_and_changed_identity(self):
        with self.assertRaises((OSError, ValueError)):
            smoke.read_regular(self.root, 10)
        path = self.root / "artifact.json"
        path.write_bytes(b"12345678901")
        with self.assertRaisesRegex(ValueError, "exceeds limit"):
            smoke.read_regular(path, 10)
        with mock.patch.object(gates.os.path, "samestat", return_value=False), \
                self.assertRaisesRegex(ValueError, "identity changed"):
            smoke.read_regular(path, 100)
        with mock.patch.object(smoke.os.path, "lexists", return_value=True):
            report = self.run_fixture()
        self.assertEqual(report["result"], "internal-error")

    def test_dry_print_never_launches_client(self):
        with mock.patch.object(smoke, "invoke", side_effect=AssertionError("must not launch")), \
                contextlib.redirect_stdout(io.StringIO()) as output:
            smoke.run_smoke(self.client, VERSION, COMMIT, self.out, dry_print=True)
        self.assertEqual(len(output.getvalue().splitlines()), 4)
        self.assertFalse((self.out / "smoke.json").exists())

    def test_cli_validation_checks_expected_identity_and_result(self):
        self.run_fixture()
        for extra, expected in (([], 0), (["--commit", "f" * 40], 1)):
            with mock.patch.object(sys, "argv", ["native_smoke.py", "validate", str(self.out / "smoke.json"), *extra]), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(smoke.main(), expected)


if __name__ == "__main__":
    unittest.main()
