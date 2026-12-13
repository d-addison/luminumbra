#!/usr/bin/env python3
"""Offline tests for the staged binary identity gate."""

from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_binary_identity as identity_check
import validate_release_gates as gates

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS


COMMIT = "0123456789abcdef0123456789abcdef01234567"
SHA12 = COMMIT[:12]
REVISION = 11


def report(version="0.3.2-rc.1", sha=SHA12, **overrides):
    core = version.split("-", 1)[0]
    prerelease = version.split("-", 1)[1] if "-" in version else ""
    value = {"version": version, "numeric": core, "prerelease": prerelease, "git_sha": sha,
             "authority_rules_revision": REVISION}
    value.update(overrides)
    return value


class FakeBinaries:
    """Answer --version-json and --version per binary name; record every launch."""

    def __init__(self, **per_binary):
        self.per_binary = per_binary
        self.calls = []

    def __call__(self, command, timeout):
        name, flag = Path(command[0]).name.split(".")[0], command[1]
        self.calls.append((name, flag, timeout))
        value = self.per_binary.get(name, report())
        if isinstance(value, Exception):
            raise value
        if isinstance(value, tuple):
            return value
        if flag == "--version-json":
            return 0, (json.dumps(value, separators=(",", ":")) + "\n").encode()
        return 0, (f"{value['version']} git_sha={value['git_sha']} "
                   f"authority_rules_revision={value['authority_rules_revision']}\n").encode()


class StageCase(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        (self.root / "bin").mkdir()
        suffix = ".exe" if os.name == "nt" else ""
        for name in identity_check.BINARIES:
            (self.root / "bin" / f"{name}{suffix}").write_bytes(b"")

    def check(self, runner, version="0.3.2-rc.1", commit=COMMIT):
        return identity_check.check_root(self.root, version, commit, runner)


class IdentityGateTests(StageCase):
    def test_complete_fixture_passes_for_release_candidate_and_final(self):
        for version in ("0.3.2-rc.1", "0.3.2", "10.20.30-rc.12"):
            with self.subTest(version=version):
                runner = FakeBinaries(luminumbra_client_app=report(version), luminumbra_server_app=report(version))
                self.assertEqual(self.check(runner, version)["version"], version)
                self.assertEqual({(name, flag) for name, flag, _ in runner.calls},
                                 {(name, flag) for name in identity_check.BINARIES
                                  for flag in ("--version-json", "--version")})

    def test_untagged_display_form_is_accepted_when_the_commit_matches(self):
        display = report("0.3.2-rc.1+" + SHA12)
        runner = FakeBinaries(luminumbra_client_app=display, luminumbra_server_app=display)
        self.assertEqual(self.check(runner)["git_sha"], SHA12)

    def test_dev_build_cannot_ship_as_a_release(self):
        for expected in ("0.3.2", "0.3.2-rc.1"):
            for wrong in ("0.3.2-dev+" + SHA12, "0.3.2-dev"):
                with self.subTest(expected=expected, wrong=wrong):
                    runner = FakeBinaries(luminumbra_client_app=report(wrong),
                                          luminumbra_server_app=report(wrong))
                    with self.assertRaisesRegex(gates.GateError, "not " + expected):
                        self.check(runner, expected)

    def test_wrong_version_is_refused(self):
        for wrong in ("0.3.2-rc.2", "0.3.1", "0.3.2-dev", "0.3.2", "0.3.3-rc.1"):
            with self.subTest(wrong=wrong):
                runner = FakeBinaries(luminumbra_client_app=report(wrong), luminumbra_server_app=report(wrong))
                with self.assertRaisesRegex(gates.GateError, "not 0.3.2-rc.1"):
                    self.check(runner)

    def test_server_alone_reporting_another_version_is_refused(self):
        runner = FakeBinaries(luminumbra_server_app=report("0.3.2-rc.2"))
        with self.assertRaisesRegex(gates.GateError, "luminumbra_server_app"):
            self.check(runner)

    def test_wrong_or_unknown_commit_is_refused(self):
        for sha in ("unknown", "f" * 12, SHA12.upper(), SHA12[:8], ""):
            with self.subTest(sha=sha):
                runner = FakeBinaries(luminumbra_client_app=report(sha=sha), luminumbra_server_app=report(sha=sha))
                with self.assertRaisesRegex(gates.GateError, "git_sha"):
                    self.check(runner)

    def test_client_and_server_must_agree(self):
        runner = FakeBinaries(luminumbra_server_app=report(authority_rules_revision=REVISION + 1))
        with self.assertRaisesRegex(gates.GateError, "different identities"):
            self.check(runner)

    def test_malformed_identity_is_refused(self):
        bad = (report(extra="x"), {k: v for k, v in report().items() if k != "numeric"},
               report(authority_rules_revision=-1), report(authority_rules_revision="11"),
               report(authority_rules_revision=True), report(numeric="0.3.3"))
        for value in bad:
            with self.subTest(value=value):
                with self.assertRaises(gates.GateError):
                    self.check(FakeBinaries(luminumbra_client_app=value))

    def test_failed_launches_are_refused(self):
        cases = {"nonzero exit": (1, b""), "empty output": (0, b""), "not json": (0, b"hello\n"),
                 "two lines": (0, b"{}\n{}\n"), "no newline": (0, b"{}"),
                 "timeout": gates.GateError("client probe timed out"),
                 "no start": gates.GateError("client probe could not start")}
        for label, answer in cases.items():
            with self.subTest(label=label), self.assertRaises(gates.GateError):
                self.check(FakeBinaries(luminumbra_client_app=answer))

    def test_plain_version_must_match_the_json_identity(self):
        def runner(command, timeout):
            if command[1] == "--version":
                return 0, b"0.3.2-rc.1 git_sha=" + SHA12.encode() + b" authority_rules_revision=99\n"
            return FakeBinaries()(command, timeout)
        with self.assertRaisesRegex(gates.GateError, "--version disagrees"):
            self.check(runner)

    def test_missing_staged_binary_is_refused(self):
        for name in identity_check.BINARIES:
            with self.subTest(name=name):
                for path in (self.root / "bin").glob(f"{name}*"):
                    path.rename(path.with_suffix(".moved"))
                with self.assertRaisesRegex(gates.GateError, "missing"):
                    self.check(FakeBinaries())
                for path in (self.root / "bin").glob(f"{name}*.moved"):
                    path.rename(path.with_suffix(""))

    def test_bad_arguments_are_refused_before_launching(self):
        runner = FakeBinaries()
        for version, commit in (("0.3.2-dev", COMMIT), ("v0.3.2", COMMIT), ("0.3.2", COMMIT[:12]), ("0.3.2", "")):
            with self.subTest(version=version, commit=commit), self.assertRaises(gates.GateError):
                identity_check.check_root(self.root, version, commit, runner)
        self.assertEqual(runner.calls, [])


ENDLESS = ("import sys, time\n"
           "chunk = b'x' * 65536\n"
           "while True:\n"
           "    sys.stdout.buffer.write(chunk)\n"
           "    sys.stdout.buffer.flush()\n"
           "    time.sleep(0.001)\n")


class RunBinaryTests(unittest.TestCase):
    """Drive the real run_binary against real child processes."""

    TIMEOUT = HANG_GUARD_SECONDS
    CAP = 1024

    def launched(self):
        started = []
        real = subprocess.Popen

        def record(*args, **kwargs):
            started.append(real(*args, **kwargs))
            return started[-1]

        return started, mock.patch.object(identity_check.subprocess, "Popen", side_effect=record)

    def assert_overflow_is_prompt(self, call):
        started, patch = self.launched()
        begin = time.process_time()
        with patch, mock.patch.object(identity_check, "OUTPUT_LIMIT", self.CAP):
            with self.assertRaisesRegex(gates.GateError, f"printed more than {self.CAP} bytes"):
                call()
        self.assertLess(time.process_time() - begin, 3.0)
        self.assertTrue(started)
        for process in started:
            self.assertIsNotNone(process.poll(), "the child must be killed and reaped")
            self.assertTrue(process.stdout.closed, "the pipe must be closed")

    def test_endless_output_is_cut_at_the_cap_long_before_the_timeout(self):
        self.assert_overflow_is_prompt(
            lambda: identity_check.run_binary([sys.executable, "-c", ENDLESS], self.TIMEOUT))

    def test_version_flag_output_is_capped_too(self):
        document = json.dumps(report(), separators=(",", ":"))
        script = ("import sys\nif sys.argv[1] == '--version-json':\n"
                  f"    print({document!r})\nelse:\n    exec(sys.argv[2])\n")

        def staged(command, timeout):
            return identity_check.run_binary(
                [sys.executable, "-c", script, command[1], ENDLESS], timeout)

        self.assert_overflow_is_prompt(
            lambda: identity_check.binary_identity(Path("fake"), "0.3.2-rc.1", COMMIT, staged, self.TIMEOUT))

    def test_small_output_is_returned_unchanged_with_crlf_normalised(self):
        script = "import sys\nsys.stdout.buffer.write(b'one\\r\\ntwo\\n')\nsys.exit(3)\n"
        self.assertEqual(identity_check.run_binary([sys.executable, "-c", script], self.TIMEOUT),
                         (3, b"one\ntwo\n"))

    def test_output_exactly_at_the_cap_is_accepted(self):
        script = f"import sys\nsys.stdout.buffer.write(b'y' * {self.CAP})\n"
        with mock.patch.object(identity_check, "OUTPUT_LIMIT", self.CAP):
            self.assertEqual(identity_check.run_binary([sys.executable, "-c", script], self.TIMEOUT),
                             (0, b"y" * self.CAP))

    def test_a_hung_child_times_out_and_is_reaped(self):
        started, patch = self.launched()
        with patch, self.assertRaisesRegex(gates.GateError, "timed out"):
            identity_check.run_binary([sys.executable, "-c", "import time\ntime.sleep(60)\n"], 0.5)
        self.assertIsNotNone(started[0].poll())
        self.assertTrue(started[0].stdout.closed)

    def test_a_launch_error_is_a_gate_failure(self):
        with self.assertRaisesRegex(gates.GateError, "could not start"):
            identity_check.run_binary([str(Path("missing") / "no-such-binary"), "--version"], 1.0)


class RegistrationTests(unittest.TestCase):
    def test_script_and_test_are_registered(self):
        root = Path(__file__).resolve().parents[2]
        sys.path.insert(0, str(root / "tools/ci"))
        import ci_paths
        self.assertIn("tools/release/test_check_binary_identity.py", ci_paths.PYTHON_TESTS)
        self.assertIn("tools/release/check_binary_identity.py", ci_paths.PYTHON_MODULES)
        self.assertIn("tools/release/check_binary_identity.py", ci_paths.CI_ENTRYPOINTS)
        cmake = (root / "tools/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("NAME BinaryIdentityScriptContract", cmake)
        self.assertIn('"${CMAKE_CURRENT_SOURCE_DIR}/release/test_check_binary_identity.py"', cmake)
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        self.assertEqual(workflow.count("tools/release/check_binary_identity.py --root build/stage"), 2)


class CommandLineTests(StageCase):
    def run_main(self, *extra):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = identity_check.main(["--root", str(self.root), *extra])
        return code, out.getvalue(), err.getvalue()

    def test_empty_stage_fails_closed(self):
        for path in (self.root / "bin").iterdir():
            path.unlink()
        code, out, err = self.run_main("--version", "0.3.2-rc.1", "--commit", COMMIT)
        self.assertEqual((code, out), (1, ""))
        self.assertIn("FAIL", err)

    @unittest.skipIf(os.name == "nt", "the fixture binaries are POSIX scripts")
    def test_real_processes_pass_and_a_stale_package_fails(self):
        def install(version, sha):
            for name in identity_check.BINARIES:
                path = self.root / "bin" / name
                path.write_text(
                    f"#!{sys.executable}\nimport sys\n"
                    f"v, s, r = {version!r}, {sha!r}, {REVISION}\n"
                    "if sys.argv[1] == '--version-json':\n"
                    "    c = v.split('-')[0]\n"
                    "    p = v.split('-', 1)[1] if '-' in v else ''\n"
                    "    print('{\"version\":\"%s\",\"numeric\":\"%s\",\"prerelease\":\"%s\",\"git_sha\":\"%s\","
                    "\"authority_rules_revision\":%d}' % (v, c, p, s, r))\n"
                    "else:\n"
                    "    print('%s git_sha=%s authority_rules_revision=%d' % (v, s, r))\n",
                    encoding="utf-8")
                path.chmod(path.stat().st_mode | stat.S_IXUSR)
        install("0.3.2-rc.1", SHA12)
        code, out, _ = self.run_main("--version", "0.3.2-rc.1", "--commit", COMMIT)
        self.assertEqual(code, 0, out)
        self.assertIn("PASS 0.3.2-rc.1", out)
        install("0.3.2-rc.1", "f" * 12)
        self.assertEqual(self.run_main("--version", "0.3.2-rc.1", "--commit", COMMIT)[0], 1)
        install("0.3.2-rc.1", SHA12)
        self.assertEqual(self.run_main("--version", "0.3.2", "--commit", COMMIT)[0], 1)


if __name__ == "__main__":
    unittest.main()
