#!/usr/bin/env python3
"""Exercise the injectable producer; never launch a native process."""
from __future__ import annotations

import argparse
import contextlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import capture_active_region_tour as capture
import check_active_region_tour as tour
import check_active_regions as check
from test_check_active_region_tour import quiet_packet, tree_bytes


class CaptureTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name)
        root = self.base / "repository"
        root.mkdir()
        binary = self.base / "active_region_tour"
        binary.write_bytes(b"binary")
        dump = self.base / "dump"
        dump.write_bytes(b"dump")
        self.args = argparse.Namespace(root=root, binary=binary, dump_binary=None,
                                       evidence_dir=self.base / "evidence", workers=[1, 2, 4])
        self.calls = []
        self.fail = False
        self.mismatch = False
        self.change_identity = False

    def runner(self, command, **kwargs):
        self.calls.append((command, kwargs))
        if command[:2] == ["git", "rev-parse"]:
            value = ("c" if self.change_identity and len(self.calls) > 2 else "a") * 40 + '\n'
            return subprocess.CompletedProcess(command, 0, value)
        if command[:2] == ["git", "status"]:
            return subprocess.CompletedProcess(command, 0, " M tracked\n")
        self.assertFalse(any(k.upper().startswith("LUMINUMBRA_") for k in kwargs["env"]))
        if self.fail:
            kwargs["stdout"].write(b"failure diagnostics\n")
            return subprocess.CompletedProcess(command, 1)
        if "--workers" in command:
            worker = int(command[command.index("--workers") + 1])
            packet = quiet_packet(worker)
            output = Path(command[command.index("--out") + 1])
            save = Path(command[command.index("--save-dir") + 1])
            output.write_text(check.canonical(packet), encoding="utf-8")
            for name, raw in tree_bytes(packet, worker).items():
                path = save / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(raw)
            kwargs["stdout"].write(b"tour complete\n")
        else:
            packet = check.parse((Path(command[1]).parents[3] / "packet.json").read_bytes())
            document = {} if self.mismatch else packet["ledger_dump"]
            kwargs["stdout"].write(check.canonical(document).encode())
        return subprocess.CompletedProcess(command, 0)

    def test_publishes_only_valid_bundle_and_removes_overrides(self):
        with patch.dict(os.environ, {"LUMINUMBRA_JOB_WORKERS": "9", "LUMINUMBRA_TEST": "bad"}):
            result = capture.capture(self.args, self.runner)
        self.assertTrue(result["passed"])
        root = self.args.evidence_dir
        self.assertFalse((root / "tour-bundle.pending").exists())
        manifest = check.parse((root / "tour-bundle.json").read_bytes())
        self.assertEqual(tour.validate_bundle(root, manifest), result)
        with contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(tour.main([str(root)]), 0)
        self.assertTrue(check.parse(output.getvalue().encode())["passed"])

    def test_existing_directory_and_inside_root_refused(self):
        self.args.evidence_dir.mkdir()
        with self.assertRaises(FileExistsError):
            capture.capture(self.args, self.runner)
        self.args.evidence_dir = self.args.root / "evidence"
        with self.assertRaisesRegex(ValueError, "outside root"):
            capture.capture(self.args, self.runner)
        self.assertFalse(self.args.evidence_dir.exists())

    def test_failure_retains_diagnostics_without_manifest(self):
        self.fail = True
        with self.assertRaisesRegex(ValueError, "tour process failed"):
            capture.capture(self.args, self.runner)
        self.assertFalse((self.args.evidence_dir / "tour-bundle.json").exists())
        self.assertIn(b"diagnostics", (self.args.evidence_dir / "w1/stdout.log").read_bytes())

    def test_independent_dump_match_and_mismatch(self):
        self.args.dump_binary = self.base / "dump"
        self.assertTrue(capture.capture(self.args, self.runner)["passed"])
        self.args.evidence_dir = self.base / "mismatch"
        self.mismatch = True
        with self.assertRaisesRegex(ValueError, "independent dump mismatch"):
            capture.capture(self.args, self.runner)
        self.assertFalse((self.args.evidence_dir / "tour-bundle.json").exists())

    def test_validation_failure_retains_pending_only(self):
        with patch.object(tour, "validate_bundle", side_effect=ValueError("validator refusal")):
            with self.assertRaisesRegex(ValueError, "validator refusal"):
                capture.capture(self.args, self.runner)
        self.assertTrue((self.args.evidence_dir / "tour-bundle.pending").is_file())
        self.assertFalse((self.args.evidence_dir / "tour-bundle.json").exists())

    def test_missing_packet_and_invalid_worker_set(self):
        for workers in ([1], [1, 1, 4], [True, 2, 4]):
            self.args.workers = workers
            with self.assertRaisesRegex(ValueError, "worker set"):
                capture.capture(self.args, self.runner)
        self.args.workers = [1, 2, 4]
        def missing_packet(command, **kwargs):
            result = self.runner(command, **kwargs)
            if "--out" in command:
                Path(command[command.index("--out") + 1]).unlink()
            return result
        with self.assertRaises((OSError, ValueError)):
            capture.capture(self.args, missing_packet)
        self.assertFalse((self.args.evidence_dir / "tour-bundle.json").exists())

    def test_identity_change_and_timeout_leave_no_manifest(self):
        self.change_identity = True
        with self.assertRaisesRegex(ValueError, "capture identity changed"):
            capture.capture(self.args, self.runner)
        self.assertFalse((self.args.evidence_dir / "tour-bundle.json").exists())
        self.args.evidence_dir = self.base / "timeout"
        def timeout_runner(command, **kwargs):
            if command[0] != "git":
                raise subprocess.TimeoutExpired(command, 600)
            return self.runner(command, **kwargs)
        with self.assertRaises(subprocess.TimeoutExpired):
            capture.capture(self.args, timeout_runner)
        self.assertFalse((self.args.evidence_dir / "tour-bundle.json").exists())


if __name__ == "__main__":
    unittest.main()
