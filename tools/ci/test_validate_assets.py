#!/usr/bin/env python3
"""Contracts for index-based public asset inventory generation."""

from __future__ import annotations

import hashlib
import io
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

import validate_assets as check


class InventoryTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="asset-inventory-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.git("init", "-q")

    def git(self, *args):
        return subprocess.check_output(["git", "-C", str(self.root), *args], stderr=subprocess.PIPE)

    def stage(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        self.git("-c", "core.autocrlf=false", "add", "--", name)

    def test_git_launch_count_is_constant(self):
        counts = []
        for count in (3, 12):
            for index in range(count):
                self.stage(f"data/asset {index}.bin", bytes([index]))
            with mock.patch.object(check.subprocess, "Popen", wraps=subprocess.Popen) as launch:
                inventory = check.build_inventory(self.root)
            self.assertEqual(len(inventory["files"]), count)
            counts.append(launch.call_count)
        self.assertEqual(counts[0], counts[1], f"git launch counts for 3 and 12 assets: {counts}")
        self.assertLessEqual(counts[1], 2)

    def test_published_bytes_and_unusual_names(self):
        # NTFS forbids ASCII control characters (including tab) in working-tree paths.
        unusual = "data/semi;unicode-\u00e9.bin" if os.name == "nt" else "data/tab\tunicode-\u00e9.bin"
        assets = {"data/space name.txt": b"line\n", unusual: b"\0\n\xff\r\n",
                  "data/empty": b"", "data/large": bytes(range(256)) * 1024}
        for name, data in assets.items():
            self.stage(name, data)
            (self.root / name).write_bytes(b"checkout\r\n")
        (self.root / "data/empty").unlink()
        inventory = check.build_inventory(self.root)
        self.assertEqual([f["path"] for f in inventory["files"]], sorted(assets))
        for entry in inventory["files"]:
            data = assets[entry["path"]]
            self.assertEqual(entry["bytes"], len(data))
            self.assertEqual(entry["sha256"], hashlib.sha256(data).hexdigest())

    def test_newline_path_refused(self):
        with mock.patch.object(check, "tracked", return_value=["data/new\nline"]):
            with self.assertRaisesRegex(ValueError, "newline"):
                check.build_inventory(self.root)

    def test_missing_index_path_refused(self):
        with mock.patch.object(check, "tracked", return_value=["data/absent"]):
            with self.assertRaisesRegex(ValueError, "does not exist.*index"):
                check.build_inventory(self.root)

    def test_unclassified_asset_refused(self):
        with mock.patch.object(check, "tracked", return_value=["unknown/file"]):
            with self.assertRaisesRegex(ValueError, "unclassified asset: unknown/file"):
                check.build_inventory(self.root)

    def test_bad_batch_responses_close_and_wait(self):
        oid = b"a" * 40
        responses = [b"", b"bad header\n", oid + b" tree 0\n\n",
                     oid + b" blob -1\n", oid + b" blob no\n",
                     oid + b" blob 3\nab", oid + b" blob 1\na!",
                     oid + b" blob 0", b":data/a missing\n"]
        for response in responses:
            with self.subTest(response=response):
                process = mock.MagicMock()
                process.stdin = io.BytesIO()
                process.stdout = io.BytesIO(response)
                process.wait.return_value = 0
                with mock.patch.object(check, "tracked", return_value=["data/a"]), \
                     mock.patch.object(check.subprocess, "Popen", return_value=process):
                    with self.assertRaises(ValueError):
                        check.build_inventory(self.root)
                self.assertTrue(process.stdin.closed)
                self.assertTrue(process.stdout.closed)
                process.kill.assert_called_once()
                process.wait.assert_called_once()

    def test_batch_exit_failure_is_not_accepted(self):
        process = mock.MagicMock()
        process.stdin = io.BytesIO()
        process.stdout = io.BytesIO(b"a" * 40 + b" blob 0\n\n")
        process.wait.return_value = 128
        with mock.patch.object(check, "tracked", return_value=["data/a"]), \
             mock.patch.object(check.subprocess, "Popen", return_value=process):
            with self.assertRaises(subprocess.CalledProcessError):
                check.build_inventory(self.root)
        self.assertTrue(process.stdin.closed)
        self.assertTrue(process.stdout.closed)
        process.wait.assert_called_once()

    def test_request_error_closes_and_waits(self):
        process = mock.MagicMock()
        process.stdin.write.side_effect = BrokenPipeError("reader exited")
        with mock.patch.object(check, "tracked", return_value=["data/a"]), \
             mock.patch.object(check.subprocess, "Popen", return_value=process):
            with self.assertRaisesRegex(BrokenPipeError, "reader exited"):
                check.build_inventory(self.root)
        process.kill.assert_called_once()
        process.stdin.close.assert_called_once()
        process.stdout.close.assert_called_once()
        process.wait.assert_called_once()


if __name__ == "__main__":
    unittest.main()
