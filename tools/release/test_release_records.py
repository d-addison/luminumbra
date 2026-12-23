#!/usr/bin/env python3
"""Offline regressions for capture commands and records-only publication."""

from contextlib import redirect_stderr, redirect_stdout
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import release_records as records
import validate_release_gates as gates
from test_validate_release_gates import verdict
from test_native_smoke import FAKE, WINDOWS_PLATFORM, smoke_record, sweep_verdict
from test_cross_platform_determinism import make_bundles
import native_smoke

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from fault_paths import same_path
from hang_guard import HANG_GUARD_SECONDS

VERSION = "9.8.7-rc.1"
COMMIT = "0123456789abcdef0123456789abcdef01234567"
URL = "https://github.com/owner/repository/actions/runs/123"
ROOT = Path(__file__).resolve().parents[2]


class RecordsFixture:
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.inputs = self.root / "inputs"
        self.inputs.mkdir()
        self.out = self.root / "assembled"
        self.summary = self.root / "summary.md"
        self.write_verdicts()

    def write_verdicts(self, commit=COMMIT, version=VERSION):
        for mode in ("timelapse", "survey"):
            report = verdict(commit, version)
            report["mode"] = mode
            if mode == "survey":
                report["checks"] = [check for check in report["checks"]
                                    if check["id"] in gates.VERDICT_REQUIRED_CHECK_IDS["survey"]]
            (self.inputs / f"{mode}.json").write_bytes((json.dumps(report, indent=3) + "\n").encode())
        (self.inputs / "smoke.json").write_text(json.dumps(smoke_record(version, commit)), encoding="utf-8")

    def invoke(self, *argv):
        stdout, stderr = io.StringIO(), io.StringIO()
        with redirect_stdout(stdout), redirect_stderr(stderr):
            result = records.main(list(map(str, argv)))
        return result, stdout.getvalue(), stderr.getvalue()

    def assemble(self, evidence=gates.GATE_IDS, commit=COMMIT, version=VERSION, determinism=None):
        args = ["assemble", "--repo-root", self.root, "--version", version,
                "--qualified-commit", commit, "--verdicts-in", self.inputs,
                "--out", self.out, "--summary", self.summary]
        for gate in evidence:
            args.extend(("--evidence", f"{gate}={URL}"))
        if determinism is not None:
            args.extend(("--determinism", determinism))
        return self.invoke(*args)

    def assert_refused(self, result, message):
        self.assertEqual(result[0], 1, result)
        self.assertIn("release records: FAIL:", result[2])
        self.assertIn(message, result[2])
        self.assertFalse(self.out.exists())
        for gate in gates.GATE_IDS:
            self.assertIn(gate, result[1])
            self.assertIn(gate, self.summary.read_text(encoding="utf-8"))


class RecordsTests(RecordsFixture, unittest.TestCase):
    def test_release_assembly_requires_and_retains_the_checked_determinism_bundles(self):
        version = "1.0.0-rc.1"
        self.write_verdicts(version=version)
        self.assert_refused(self.assemble(version=version), "missing cross-platform determinism")
        path = self.root / "equality.json"
        receipt = {"id": "cross-platform-determinism", "status": "passed",
                   "evidence": make_bundles(COMMIT)}
        bad = json.loads(json.dumps(receipt))
        bad["evidence"][2]["shipping"]["replay_sha256"] = "e" * 64
        path.write_text(json.dumps(bad), encoding="utf-8")
        self.assert_refused(self.assemble(version=version, determinism=path), "replay_sha256")
        path.write_text(json.dumps(receipt), encoding="utf-8")
        result = self.assemble(version=version, determinism=path)
        self.assertEqual(result[0], 0, result)
        data = (self.out / records.paths(version)[0]).read_bytes()
        record = gates.parse_json(data, gates.RECORD_LIMIT)
        self.assertEqual(gates.validate_record(record, version), COMMIT)
        self.assertEqual(record["gates"][-1], receipt)

    def test_wrong_capture_size_refuses_smoke_assembly(self):
        report = smoke_record(VERSION, COMMIT)
        sweep = sweep_verdict(VERSION, COMMIT)
        for frame in sweep["frame_records"]:
            frame.update(analysis_width=1028, analysis_height=749)
        raw = json.dumps(sweep).encode()
        report["steps"][1]["evidence"]["verdict_json"] = raw.decode()
        report["frames"] = gates.smoke_frames(gates.smoke_frame_records(raw), hashlib.sha256(raw).hexdigest())
        (self.inputs / "smoke.json").write_text(json.dumps(report), encoding="utf-8")
        self.assert_refused(self.assemble(), "unhealthy-frames")

    def test_runner_smoke_assembles_and_passes_release_gate_validation(self):
        client = self.root / "fake client.py"
        config = client.with_suffix(".json")
        client.write_text(FAKE.replace("CONFIG_PATH", repr(str(config))).replace(
            "9.8.7-dev+0123456789ab", VERSION), encoding="utf-8")
        config.write_text(json.dumps({"mode": "pass", "verdict": sweep_verdict(VERSION, COMMIT)}), encoding="utf-8")
        smoke_out = self.root / "smoke output"
        report = native_smoke.run_smoke(
            client, VERSION, COMMIT, smoke_out,
            client_launcher=[sys.executable, "-I", "-B"],
            platform_probe=lambda: dict(WINDOWS_PLATFORM))
        self.assertEqual(report["result"], "pass", report["failure"])
        data = (smoke_out / "smoke.json").read_bytes()
        (self.inputs / "smoke.json").write_bytes(data)
        result = self.assemble()
        self.assertEqual(result[0], 0, result)
        record_path, prefix = records.paths(VERSION)
        qualified = gates.validate_record(json.loads((self.out / record_path).read_bytes()), VERSION)
        self.assertEqual(gates.validate_native_verdicts(
            self.out / prefix, VERSION, (qualified,), require_smoke=True),
            ["smoke.json", "survey.json", "timelapse.json"])
        self.assertEqual((self.out / prefix / "smoke.json").read_bytes(), data)

    def test_passing_smoke_still_requires_run_evidence_without_writing(self):
        result = self.assemble(gates.GATE_IDS[:-1])
        self.assert_refused(result, records.SMOKE_MISSING)
        self.assertEqual(result[1].count(URL), 5)
        self.assertFalse((self.root / "docs").exists())

    def test_complete_record_uses_real_validators_and_unmodified_bytes(self):
        result = self.assemble()
        self.assertEqual(result[0], 0, result)
        record_path, prefix = records.paths(VERSION)
        record = json.loads((self.out / record_path).read_bytes())
        self.assertEqual(gates.validate_record(record, VERSION), COMMIT)
        self.assertEqual(gates.validate_native_verdicts(self.out / prefix, VERSION, (COMMIT,), require_smoke=True),
                         ["smoke.json", "survey.json", "timelapse.json"])
        for gate in record["gates"]:
            self.assertEqual(gate["evidence"], f"{COMMIT} {URL}")
            gates.validate_evidence(gate["evidence"], COMMIT, gate["id"])
        for source in self.inputs.iterdir():
            self.assertEqual(hashlib.sha256(source.read_bytes()).digest(),
                             hashlib.sha256((self.out / prefix / source.name).read_bytes()).digest())
        self.assertTrue((self.out / record_path).read_bytes().endswith(b"\n"))

    def test_bad_evidence_urls_unknown_duplicate_and_extra_fields(self):
        for location in (URL + " extra", URL.replace("actions/runs", "check-runs"),
                         "https://github.com/owner/repository/issues/123", "", "file.json"):
            with self.subTest(location=location):
                args = ["assemble", "--repo-root", self.root, "--version", VERSION,
                        "--qualified-commit", COMMIT, "--verdicts-in", self.inputs, "--out", self.out,
                        "--summary", self.summary, "--evidence", f"{gates.GATE_IDS[0]}={location}"]
                self.assert_refused(self.invoke(*args), "invalid evidence URL")
        for values in ([f"unknown={URL}"], [f"{gates.GATE_IDS[0]}={URL}"] * 2):
            with self.assertRaisesRegex(ValueError, "unknown or duplicate"):
                records.evidence_map(values, COMMIT)

    def test_all_verdict_failures_report_ids_and_leave_no_output(self):
        mutations = (
            (lambda value: value.update(verdict="fail"), "timelapse.json"),
            (lambda value: value["checks"][0].update(status="fail"), "twilight_cliff"),
            (lambda value: value["checks"][1].update(status="unmeasured"), "clear_moon_night_underexposed"),
            (lambda value: value["checks"].pop(2), "weather_churn"),
            (lambda value: value.update(engine_version="0.0.1"), "engine"),
            (lambda value: value.update(git_sha="f" * 12), "git_sha"),
            (lambda value: value.update(frames=0), "no frames"),
            (lambda value: value.update(mode="unknown"), "unknown mode"),
            (lambda value: value.update(checks=None), "checks"),
            (lambda value: value.update(schema="unknown"), "schema"),
            (lambda value: value.update(frame_records=[]), "frame_records"),
        )
        for mutate, message in mutations:
            with self.subTest(message=message):
                self.write_verdicts()
                path = self.inputs / "timelapse.json"
                report = json.loads(path.read_bytes())
                mutate(report)
                path.write_text(json.dumps(report), encoding="utf-8")
                self.assert_refused(self.assemble(), message)
                self.assertIn(message, self.summary.read_text(encoding="utf-8"))
        self.write_verdicts()
        value = json.loads((self.inputs / "timelapse.json").read_bytes())
        value["checks"][0]["status"] = "fail"
        value["checks"][1]["status"] = "unmeasured"
        (self.inputs / "timelapse.json").write_text(json.dumps(value), encoding="utf-8")
        result = self.assemble()
        self.assert_refused(result, "twilight_cliff")
        self.assertIn("clear_moon_night_underexposed", result[2])

    def test_versions_and_commit_are_validated_before_writes(self):
        for version in ("9.8.7-dev", "v9.8.7", "9.8", "9.8.7-rc.0", "09.8.7", "9.8.7/escape"):
            with self.subTest(version=version):
                self.assert_refused(self.assemble(version=version), "version")
        self.assert_refused(self.assemble(commit="f" * 12), "40-hex")

    def test_empty_partial_missing_modes_and_unsafe_inputs_refuse(self):
        (self.inputs / "survey.json").unlink()
        self.assert_refused(self.assemble(), "missing survey")
        (self.inputs / "timelapse.json").write_bytes(b'{"schema":')
        self.assert_refused(self.assemble(), "invalid JSON")
        (self.inputs / "timelapse.json").unlink()
        (self.inputs / "smoke.json").unlink()
        self.assert_refused(self.assemble(), "no native verdict")
        (self.inputs / "stray.txt").write_text("stray", encoding="utf-8")
        self.assert_refused(self.assemble(), "non-JSON verdict")

    def test_smoke_missing_failed_duplicate_misnamed_and_malformed_refuse(self):
        path = self.inputs / "smoke.json"
        path.unlink()
        self.assert_refused(self.assemble(), "missing smoke.json")
        self.write_verdicts()
        failed = smoke_record(VERSION, COMMIT)
        failed["steps"][3].update(status="fail", failure="world-mismatch")
        failed["steps"][3]["evidence"]["phase"]["world_hash"] = "b" * 16
        failed.update(result="world-mismatch", failure="reload: world-mismatch")
        gates.validate_smoke_record(json.dumps(failed).encode(), path.name, VERSION, (COMMIT,))
        path.write_text(json.dumps(failed), encoding="utf-8")
        self.assert_refused(self.assemble(), "smoke.json: smoke result is world-mismatch")
        expired = smoke_record(VERSION, COMMIT)
        expired["steps"][3].update(status="fail", failure="hang", clean_quit=False,
                                    exit_code=None, duration_ms=360001)
        expired["steps"][3]["evidence"]["timed_out"] = True
        expired.update(result="hang", failure="reload: hang", elapsed_ms=360031)
        gates.validate_smoke_record(json.dumps(expired).encode(), path.name, VERSION, (COMMIT,))
        path.write_text(json.dumps(expired), encoding="utf-8")
        self.assert_refused(self.assemble(), "smoke.json: smoke result is hang")
        self.write_verdicts()
        duplicate = self.inputs / "duplicate.json"
        duplicate.write_bytes(path.read_bytes())
        self.assert_refused(self.assemble(), "duplicate smoke records: duplicate.json, smoke.json")
        path.unlink()
        self.assert_refused(self.assemble(), "named smoke.json")
        duplicate.unlink()
        for data, message in ((b'{"schema":', "invalid JSON"),
                              (json.dumps(verdict(COMMIT, VERSION)).encode(), "smoke schema"),
                              (json.dumps(dict(smoke_record(VERSION, COMMIT), extra=0)).encode(), "record keys"),
                              (json.dumps(smoke_record(VERSION, "f" * 40)).encode(), "commit"),
                              (json.dumps(smoke_record("0.0.1", COMMIT)).encode(), "version"),
                              (json.dumps(dict(smoke_record(VERSION, COMMIT), platform={})).encode(), "platform")):
            with self.subTest(message=message):
                path.write_bytes(data)
                result = self.assemble()
                self.assert_refused(result, message)
                if data == b'{"schema":':
                    self.assertIn("smoke.json: invalid JSON", result[2])

    def test_existing_output_stays_unchanged(self):
        self.assertEqual(self.assemble()[0], 0)
        before = {p.relative_to(self.out): p.read_bytes() for p in self.out.rglob("*.json")}
        result = self.assemble()
        self.assertEqual(result[0], 1)
        self.assertIn("already exists", result[2])
        self.assertEqual(before, {p.relative_to(self.out): p.read_bytes() for p in self.out.rglob("*.json")})

    def test_unreadable_input_and_failed_staging_leave_no_output(self):
        with mock.patch.object(records, "read_regular", side_effect=PermissionError("input denied")):
            self.assert_refused(self.assemble(), "input denied")
        with mock.patch.object(records, "write_payload", side_effect=OSError("write failed")):
            self.assert_refused(self.assemble(), "write failed")
        self.assertFalse(list(self.root.glob("release-records-*")))

    def test_summary_failure_precedes_output_publication(self):
        self.summary.mkdir()
        result = self.assemble()
        self.assertEqual(result[0], 1, result)
        self.assertIn("release records: FAIL:", result[2])
        self.assertFalse(self.out.exists())
        for gate in gates.GATE_IDS:
            self.assertIn(gate, result[1])

    def test_linked_summary_refuses_before_writing(self):
        outside = self.root / "outside.md"
        outside.write_bytes(b"untouched\n")
        lstat = records.os.lstat
        if os.name == "nt":
            self.summary.write_bytes(b"")
            def attributes(path, *args, **kwargs):
                info = lstat(path, *args, **kwargs)
                if same_path(path, self.summary):
                    return SimpleNamespace(st_mode=info.st_mode, st_file_attributes=0x400)
                return info
            with mock.patch.object(records.os, "lstat", side_effect=attributes):
                result = self.assemble()
        else:
            self.summary.symlink_to(outside)
            result = self.assemble()
        self.assertEqual(result[0], 1, result)
        self.assertIn("symlink or reparse", result[2])
        self.assertFalse(self.out.exists())
        self.assertEqual(outside.read_bytes(), b"untouched\n")

    def test_parent_traversal_cannot_hide_a_link_and_plain_parent_paths_work(self):
        directory = self.root / "ordinary"
        directory.mkdir()
        self.assertEqual(records.safe_parents(directory / ".." / "inputs"), self.inputs)
        alias = self.root / "alias"
        outside = self.root / "outside" / "child"
        outside.mkdir(parents=True)
        (outside.parent / "secret.json").write_bytes(b"outside")
        lstat = records.os.lstat
        if os.name == "nt":
            alias.mkdir()
        else:
            alias.symlink_to(outside, target_is_directory=True)
        def attributes(path, *args, **kwargs):
            info = lstat(path, *args, **kwargs)
            if os.name == "nt" and same_path(path, alias):
                return SimpleNamespace(st_mode=info.st_mode, st_file_attributes=0x400)
            return info
        with mock.patch.object(records.os, "lstat", side_effect=attributes):
            for path in (alias / ".." / "secret.json", self.root / "missing" / ".." / "alias" / "secret.json"):
                with self.subTest(path=path), self.assertRaisesRegex(ValueError, "symlink or reparse"):
                    records.read_regular(path, 100)

    def test_oversized_and_nonregular_verdicts_are_bounded(self):
        for index in range(gates.VERDICT_FILE_LIMIT):
            (self.inputs / f"extra-{index}.json").write_bytes(b"{}")
        self.assert_refused(self.assemble(), "too many verdict files")
        shutil.rmtree(self.inputs)
        self.inputs.mkdir()
        oversized = self.inputs / "large.json"
        with oversized.open("wb") as stream:
            stream.truncate(gates.VERDICT_LIMIT + 1)
        self.assert_refused(self.assemble(), "size limit")
        oversized.unlink()
        if hasattr(os, "mkfifo"):
            os.mkfifo(self.inputs / "pipe.json")
            self.assert_refused(self.assemble(), "regular file")
        else:
            (self.inputs / "directory.json").mkdir()
            self.assertEqual(self.assemble()[0], 1)

    def test_real_isolated_capture_cli_does_not_launch_client(self):
        result = subprocess.run([sys.executable, "-I", "-B", str(Path(records.__file__)),
                                 "capture", "--client", "absent-client", "--out", str(self.out), "--dry-print"],
                                capture_output=True, text=True, check=False, timeout=HANG_GUARD_SECONDS, encoding="utf-8")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count("--hidden-window"), 2)
        self.assertFalse(self.out.exists())

    def test_capture_commands_are_hidden_silent_and_compatible(self):
        result = self.invoke("capture", "--client", "client", "--out", self.root / "verdicts", "--dry-print")
        self.assertEqual(result[0], 0, result)
        self.assertFalse((self.root / "verdicts").exists())
        commands = result[1].splitlines()[:-1]
        self.assertEqual(len(commands), len(records.CAPTURE_RECIPES))
        for command, recipe in zip(commands, records.CAPTURE_RECIPES):
            for flag in ("--hidden-window", "--no-audio", "--verdict-out", "--auto-create-world", "--auto-enter-world"):
                self.assertIn(flag, command)
            self.assertGreater(recipe["timeout"], 120)
        flags = records.CAPTURE_RECIPES[0]["flags"]
        self.assertEqual(flags[flags.index("--timelapse-weather") + 1], "clear")
        self.assertEqual(records.CAPTURE_RECIPES[0]["env"]["LUMIN_MOON"], "1")
        frames = int(flags[flags.index("--timelapse-frames") + 1])
        daystep = float(flags[flags.index("--timelapse-daystep") + 1])
        self.assertGreaterEqual((frames - 1) * daystep, 0.999)
        self.assertLessEqual(frames, 10000)
        for recipe in records.CAPTURE_RECIPES:
            for incompatible in ("--scenario", "--capture-diagnostics", "--temporal-span", "--scene-config",
                                 "--render-benchmark", "--frame-scan", "--ui-screenshot", "--ui-thumbs"):
                self.assertNotIn(incompatible, recipe["flags"])
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        self.assertIn('"--timelapse-weather accepts only clear in a timelapse run"', source)

    def test_wrong_capture_size_refuses_capture(self):
        def client(command, **kwargs):
            value = verdict()
            for frame in value["frame_records"]:
                frame.update(analysis_width=1028, analysis_height=749)
            Path(command[command.index("--verdict-out") + 1]).write_text(json.dumps(value), encoding="utf-8")
            return subprocess.CompletedProcess(command, 0)
        with mock.patch.object(records.subprocess, "run", side_effect=client):
            result = self.invoke("capture", "--client", "client", "--out", self.root / "verdicts")
        self.assertEqual(result[0], 1, result)
        self.assertIn("capture size requires 3840x1600 (analysis 1920x800); got analysis 1028x749", result[2])

    def test_capture_exit_missing_timeout_and_check_failure(self):
        for kind in ("exit", "missing", "timeout", "check"):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory(dir=self.root) as directory:
                def client(command, **kwargs):
                    self.assertNotIn("shell", kwargs)
                    self.assertIn("--hidden-window", command)
                    if kind == "timeout":
                        raise subprocess.TimeoutExpired(command, kwargs["timeout"])
                    if kind != "missing":
                        value = verdict()
                        if kind == "check":
                            value["checks"][0]["status"] = "unmeasured"
                        Path(command[command.index("--verdict-out") + 1]).write_text(json.dumps(value), encoding="utf-8")
                    return subprocess.CompletedProcess(command, 2 if kind == "exit" else 0)
                with mock.patch.object(records.subprocess, "run", side_effect=client) as run:
                    result = self.invoke("capture", "--client", "client", "--out", Path(directory) / "verdicts")
                self.assertEqual(result[0], 1, result)
                self.assertEqual(run.call_count, 2)
                if kind == "check":
                    self.assertIn("twilight_cliff", result[2])

    def test_capture_ignores_the_settings_of_the_account_that_runs_it(self):
        # A saved 110 degree field of view changed the judged sky band and the verdict.
        personal = self.root / "personal"
        for name in ("Luminumbra", "luminumbra"):
            (personal / name).mkdir(parents=True, exist_ok=True)
            (personal / name / "settings.json").write_text('{"user": {"video": {"fov": 110}}}', encoding="utf-8")
        seen = []
        def client(command, **kwargs):
            for name in ("APPDATA", "XDG_CONFIG_HOME"):
                folder = Path(kwargs["env"][name])
                self.assertTrue(folder.is_absolute(), folder)
                self.assertEqual(list(folder.iterdir()), [])
            # The client saves settings on exit; the next recipe must not load them.
            (Path(kwargs["env"]["APPDATA"]) / "settings.json").write_text("{}", encoding="utf-8")
            seen.append(kwargs["env"]["APPDATA"])
            Path(command[command.index("--verdict-out") + 1]).write_text(json.dumps(verdict()), encoding="utf-8")
            return subprocess.CompletedProcess(command, 0)
        personal_env = {"APPDATA": str(personal), "XDG_CONFIG_HOME": str(personal)}
        with mock.patch.dict(records.os.environ, personal_env), \
                mock.patch.object(records.subprocess, "run", side_effect=client):
            for _ in range(2):
                result = self.invoke("capture", "--client", "client", "--out", self.root / "verdicts")
                self.assertEqual(result[0], 0, result)
        self.assertEqual(len(seen), 2 * len(records.CAPTURE_RECIPES))

    def test_fresh_capture_replaces_stale_verdict(self):
        output = self.root / "raw"
        output.mkdir()
        for recipe in records.CAPTURE_RECIPES:
            (output / (recipe["name"] + ".json")).write_text("stale", encoding="utf-8")
        def client(command, **kwargs):
            path = Path(command[command.index("--verdict-out") + 1])
            self.assertEqual(path.read_text(encoding="utf-8"), "stale")
            path.write_text(json.dumps(verdict()), encoding="utf-8")
            return subprocess.CompletedProcess(command, 0)
        with mock.patch.object(records.subprocess, "run", side_effect=client):
            result = self.invoke("capture", "--client", "client", "--out", output)
        self.assertEqual(result[0], 0, result)


class GitRecordsTests(RecordsFixture, unittest.TestCase):
    def setUp(self):
        super().setUp()
        self.repo = self.root / "repo"
        self.repo.mkdir()
        self.env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
        self.env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
                        GIT_AUTHOR_NAME="Fixture", GIT_COMMITTER_NAME="Fixture",
                        GIT_AUTHOR_EMAIL="fixture" + "@" + "example.invalid",
                        GIT_COMMITTER_EMAIL="fixture" + "@" + "example.invalid",
                        GIT_AUTHOR_DATE="2000-01-01T00:00:00+00:00", GIT_COMMITTER_DATE="2000-01-01T00:00:00+00:00")
        self.git("init", "-q", "--template=")
        self.git("symbolic-ref", "HEAD", "refs/heads/main")
        (self.repo / "shipping.txt").write_text("qualified\n", encoding="utf-8")
        self.base = self.commit()
        self.git("update-ref", "refs/remotes/origin/main", self.base)
        self.write_verdicts(self.base)

    def git(self, *args, data=None):
        return subprocess.check_output(["git", "-C", str(self.repo), *args], input=data, env=self.env).decode().strip()

    def commit(self):
        self.git("add", "--all")
        tree = self.git("write-tree")
        parents = ("-p", self.base) if hasattr(self, "base") else ()
        commit = self.git("commit-tree", tree, *parents, data=b"fixture\n")
        self.git("update-ref", "HEAD", commit)
        return commit

    def assembled(self):
        result = self.assemble(commit=self.base)
        self.assertEqual(result[0], 0, result)

    def test_apply_and_committed_record_validate_on_main_first_parent(self):
        self.assembled()
        result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 0, result)
        records.guard(self.repo, VERSION)
        commit = self.commit()
        self.git("update-ref", "refs/remotes/origin/main", commit)
        self.assertEqual(gates.validate_git_record(self.repo, VERSION, commit), self.base)
        records.guard(self.repo, VERSION, self.base, commit)

    def test_attested_record_bytes_survive_git_add_and_checkout_on_both_newline_settings(self):
        (self.repo / ".gitattributes").write_bytes((ROOT / ".gitattributes").read_bytes())
        self.base = self.commit()
        self.git("update-ref", "refs/remotes/origin/main", self.base)
        self.write_verdicts(self.base)
        # Model the native Windows text writer even on POSIX. JSON accepts these
        # newlines; Git must preserve the bytes whose digests were attested.
        for path in self.inputs.iterdir():
            payload = (json.dumps(json.loads(path.read_bytes()), indent=2) + "\n").encode("utf-8")
            path.write_bytes(payload.replace(b"\n", b"\r\n"))
        self.assembled()
        record = self.out / records.paths(VERSION)[0]
        record.write_bytes(record.read_bytes().replace(b"\n", b"\r\n"))
        attested = records.source_tree(self.out, VERSION)
        for autocrlf in ("false", "true"):
            with self.subTest(autocrlf=autocrlf):
                self.git("config", "core.autocrlf", autocrlf)
                result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
                self.assertEqual(result[0], 0, result)
                self.git("add", "--all")
                for name in sorted(attested, key=lambda name: (not name.endswith("/smoke.json"), name)):
                    data = attested[name]
                    self.assertIn(b"\r\n", data, name)
                    staged = subprocess.check_output(["git", "-C", str(self.repo), "show", ":" + name], env=self.env)
                    self.assertEqual(staged, data, name)
                self.commit()
                self.git("checkout-index", "--force", "--", *attested)
                for name, data in attested.items():
                    self.assertEqual((self.repo / name).read_bytes(), data, name)

    def test_apply_checks_all_inputs_before_copy_and_rolls_back_its_files(self):
        self.assembled()
        source = self.out / records.paths(VERSION)[0]
        value = json.loads(source.read_bytes())
        source.write_text(json.dumps(dict(value, version="0.0.1")), encoding="utf-8")
        result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 1)
        self.assertFalse((self.repo / "docs").exists())
        source.write_text(json.dumps(value), encoding="utf-8")
        guard = records.guard
        def check(root, version):
            guard(root, version)
            if (self.repo / records.paths(VERSION)[0]).exists():
                raise gates.GateError("post-copy refusal")
        with mock.patch.object(records, "guard", side_effect=check):
            result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 1)
        self.assertIn("post-copy refusal", result[2])
        self.assertEqual(self.git("status", "--porcelain"), "")
        self.assertFalse(list((self.repo / "docs").rglob("*.json")))

    def test_smoke_has_its_own_size_bound(self):
        path = self.inputs / "smoke.json"
        # Small test bounds exercise every read site without allocating 64 MiB.
        data = path.read_bytes() + b" " * 4096
        capture_limit = max((self.inputs / f"{mode}.json").stat().st_size
                            for mode in ("survey", "timelapse"))
        capture_limit = max(capture_limit, len(smoke_record(VERSION, self.base)["steps"][1]["evidence"]["verdict_json"].encode()))
        self.assertGreater(len(data), capture_limit)
        with mock.patch.object(gates, "VERDICT_LIMIT", capture_limit), \
                mock.patch.object(gates, "SMOKE_LIMIT", len(data)):
            path.write_bytes(data)
            result = self.assemble(commit=self.base)
            self.assertEqual(result[0], 0, result)
            payload = records.source_tree(self.out, VERSION)
            self.assertEqual(payload[records.paths(VERSION)[1] + "smoke.json"], data)
            # A second apply must also read the existing larger smoke for rollback.
            for _ in range(2):
                result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
                self.assertEqual(result[0], 0, result)
                self.assertEqual((self.repo / records.paths(VERSION)[1] / "smoke.json").read_bytes(), data)
            shutil.rmtree(self.out)
            path.write_bytes(data + b" ")
            self.assert_refused(self.assemble(commit=self.base), "size limit: smoke.json")

    def test_apply_refuses_invalid_smoke_before_writing(self):
        self.assembled()
        path = self.out / records.paths(VERSION)[1] / "smoke.json"
        original = path.read_bytes()
        duplicate = path.with_name("duplicate.json")
        for case in ("missing", "partial", "failed", "duplicate", "platform"):
            with self.subTest(case=case):
                path.write_bytes(original)
                if case == "missing":
                    path.unlink()
                elif case == "partial":
                    path.write_bytes(b'{"schema":')
                elif case == "duplicate":
                    duplicate.write_bytes(original)
                else:
                    report = json.loads(original)
                    if case == "failed":
                        report["steps"][3].update(status="fail", failure="world-mismatch")
                        report["steps"][3]["evidence"]["phase"]["world_hash"] = "b" * 16
                        report.update(result="world-mismatch", failure="reload: world-mismatch")
                    else:
                        report["platform"] = {}
                    path.write_text(json.dumps(report), encoding="utf-8")
                result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
                self.assertEqual(result[0], 1, result)
                self.assertFalse((self.repo / "docs").exists())
                self.assertEqual(self.git("status", "--porcelain"), "")
                duplicate.unlink(missing_ok=True)

    def test_apply_replaces_a_tracked_draft_and_restores_it_on_failure(self):
        record_path = self.repo / records.paths(VERSION)[0]
        record_path.parent.mkdir(parents=True)
        record_path.write_bytes(b'{"status":"pending"}\n')
        draft_verdict = self.repo / records.paths(VERSION)[1] / "survey.json"
        draft_verdict.parent.mkdir(parents=True)
        draft_verdict.write_bytes(b'{"verdict":"unmeasured"}\n')
        self.base = self.commit()
        self.write_verdicts(self.base)
        self.assembled()
        before = record_path.read_bytes()
        guard = records.guard
        def refuse_after_copy(root, version):
            guard(root, version)
            if record_path.read_bytes() != before:
                raise gates.GateError("post-copy refusal")
        with mock.patch.object(records, "guard", side_effect=refuse_after_copy):
            result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 1, result)
        self.assertEqual(record_path.read_bytes(), before)
        self.assertEqual(draft_verdict.read_bytes(), b'{"verdict":"unmeasured"}\n')
        self.assertEqual(self.git("status", "--porcelain"), "")
        result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 0, result)
        self.assertEqual(gates.validate_record(json.loads(record_path.read_bytes()), VERSION), self.base)
        gates.validate_native_verdicts(draft_verdict.parent, VERSION, (self.base,))

    def test_apply_refuses_leftover_verdicts_before_writing_and_accepts_empty_directory(self):
        directory = self.repo / records.paths(VERSION)[1]
        directory.mkdir(parents=True)
        leftover = directory / "previous.json"
        leftover.write_bytes(b'{"verdict":"unmeasured"}\n')
        self.base = self.commit()
        self.write_verdicts(self.base)
        self.assembled()
        result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 1, result)
        self.assertIn("refusing stale reports", result[2])
        self.assertEqual(self.git("status", "--porcelain"), "")
        self.assertFalse((self.repo / records.paths(VERSION)[0]).exists())
        self.assertEqual(leftover.read_bytes(), b'{"verdict":"unmeasured"}\n')
        leftover.unlink()
        self.base = self.commit()
        self.write_verdicts(self.base)
        shutil.rmtree(self.out)
        self.assembled()
        result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 0, result)

    def test_guard_refuses_every_outside_path_and_hostile_apply_without_mutation(self):
        self.assembled()
        for path in (".github/workflows/stray.yml", f"docs/release-gates/verdicts/v{VERSION}/nested/a.json",
                     f"docs/release-gates/verdicts/v{VERSION}/stray.txt", "docs/release-gates/v0.0.1.json", "stray.txt"):
            with self.subTest(path=path):
                target = self.repo / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text("stray", encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "outside records-only"):
                    records.guard(self.repo, VERSION)
                target.unlink()
                source = self.out / path
                source.parent.mkdir(parents=True, exist_ok=True)
                source.write_text("hostile", encoding="utf-8")
                result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
                self.assertEqual(result[0], 1, result)
                self.assertFalse((self.repo / records.paths(VERSION)[0]).exists())
                source.unlink()
                # Empty hostile directories are also refused; restore the known-good source.
                shutil.rmtree(self.out)
                self.assembled()

    def test_guard_deletion_rename_and_commit_range(self):
        original = self.repo / "shipping.txt"
        original.unlink()
        with self.assertRaisesRegex(ValueError, "deletion"):
            records.guard(self.repo, VERSION)
        commit = self.commit()
        with self.assertRaises(ValueError):
            records.guard(self.repo, VERSION, self.base, commit)
        self.git("reset", "--hard", self.base)
        self.git("mv", "shipping.txt", "renamed.txt")
        with self.assertRaisesRegex(ValueError, "rename"):
            records.guard(self.repo, VERSION)
        commit = self.commit()
        with self.assertRaises(ValueError):
            records.guard(self.repo, VERSION, self.base, commit)

    def test_guard_refuses_renames_and_deletions_inside_allowed_verdict_paths(self):
        original = self.repo / records.paths(VERSION)[1] / "original.json"
        original.parent.mkdir(parents=True)
        original.write_bytes(b"{}\n")
        self.base = self.commit()
        self.git("mv", str(original.relative_to(self.repo)),
                 str(original.with_name("renamed.json").relative_to(self.repo)))
        with self.assertRaisesRegex(ValueError, "rename"):
            records.guard(self.repo, VERSION)
        with self.assertRaisesRegex(ValueError, "rename"):
            records.guard(self.repo, VERSION, self.base, self.commit())
        self.git("reset", "--hard", self.base)
        original.unlink()
        with self.assertRaisesRegex(ValueError, "deletion"):
            records.guard(self.repo, VERSION)
        with self.assertRaisesRegex(ValueError, "deletion"):
            records.guard(self.repo, VERSION, self.base, self.commit())

    def test_symlink_sources_destinations_and_guard(self):
        # Git can represent a symlink on Windows without symlink privilege.
        name = records.paths(VERSION)[1] + "link.json"
        blob = self.git("hash-object", "-w", "--stdin", data=b"shipping.txt")
        for mode, target in (("120000", blob), ("160000", self.base)):
            with self.subTest(mode=mode):
                self.git("update-index", "--add", "--cacheinfo", f"{mode},{target},{name}")
                with self.assertRaises(ValueError):
                    records.guard(self.repo, VERSION)
                commit = self.commit_index()
                with self.assertRaises(ValueError):
                    records.guard(self.repo, VERSION, self.base, commit)
                self.git("reset", "--hard", self.base)
        if os.name == "nt":
            # Reparse rejection is exercised without relying on Windows privileges.
            info = mock.Mock(st_file_attributes=0x400)
            self.assertTrue(records.reparse(info))
            return
        self.assembled()
        link = self.out / "stray.json"
        link.symlink_to(self.inputs / "survey.json")
        result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 1, result)
        self.assertFalse((self.repo / records.paths(VERSION)[0]).exists())
        link.unlink()
        destination = self.repo / "docs"
        destination.symlink_to(self.root / "outside", target_is_directory=True)
        result = self.invoke("apply", "--repo-root", self.repo, "--version", VERSION, "--from", self.out)
        self.assertEqual(result[0], 1, result)
        self.assertFalse((self.root / "outside").exists())

    def commit_index(self):
        tree = self.git("write-tree")
        return self.git("commit-tree", tree, "-p", self.base, data=b"fixture\n")


if __name__ == "__main__":
    unittest.main()
