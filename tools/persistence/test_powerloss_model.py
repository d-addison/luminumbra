#!/usr/bin/env python3
"""Regressions for the offline model and real syscall observer."""
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import powerloss_model as model
import recovery_qualification_runner as runner

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402


def root():
    return {"seq": 1, "event": "root", "dev": 1, "ino": 1}


def file_event(sequence, data, inode=2):
    return {"seq": sequence, "event": "fsync_file", "dev": 1, "ino": inode, "data": data}


def directory_event(sequence, names):
    return {"seq": sequence, "event": "fsync_dir", "dev": 1, "ino": 1,
            "entries": [{"name": name, "ino": inode, "type": "file"} for name, inode in names]}


class ModelTests(unittest.TestCase):
    def test_file_requires_directory_sync(self):
        events = [root(), file_event(2, b"bytes")]
        self.assertEqual(model.durable_image(events), {})
        events.append(directory_event(3, [("member", 2)]))
        self.assertEqual(model.durable_image(events), {"member": b"bytes"})
        self.assertEqual(model.first_durable_sequence(events, "member", b"bytes"), 3)
        self.assertEqual(model.durable_image(events, upto=2), {})

    def test_rename_without_directory_sync_and_append(self):
        events = [root(), file_event(2, b"old"), directory_event(3, [("old", 2)]),
                  file_event(4, b"flushed")]
        self.assertEqual(model.durable_image(events), {"old": b"flushed"})
        events.append(directory_event(5, [("renamed", 2)]))
        self.assertEqual(model.durable_image(events), {"renamed": b"flushed"})

    def test_recycled_inode_loses_snapshot(self):
        events = [root(), file_event(2, b"old"), directory_event(3, [("old", 2)]),
                  {"seq": 4, "event": "create", "dev": 1, "ino": 2},
                  directory_event(5, [("new", 2)])]
        self.assertEqual(model.durable_image(events), {"new": b""})
        identities = {}
        self.assertEqual(model.durable_image(events, upto=4, identities=identities), {"old": b""})
        self.assertEqual(identities, {"": (1, 1), "old": None})

    @unittest.skipUnless(sys.platform.startswith("linux"), "requires Linux descriptor traversal")
    def test_native_identity_includes_root_and_empty_directories(self):
        with tempfile.TemporaryDirectory() as temporary:
            root_dir = Path(temporary)
            nested = root_dir / "empty"
            nested.mkdir()
            actual = {}
            self.assertEqual(model.read_tree(root_dir, identities=actual), {})
            info = root_dir.stat()
            events = [{"seq": 1, "event": "root", "dev": info.st_dev, "ino": info.st_ino},
                      {"seq": 2, "event": "fsync_dir", "dev": info.st_dev, "ino": info.st_ino,
                       "entries": [{"name": "empty", "ino": nested.stat().st_ino, "type": "dir"}]}]
            expected = {}
            self.assertEqual(model.durable_image(events, identities=expected), {})
            self.assertEqual(set(expected), {"", "empty"})
            self.assertEqual(actual, expected)

    def test_empty_directory_dag_has_a_traversal_budget(self):
        events = [root()]
        for inode in range(1, 14):
            events.append({"seq": len(events) + 1, "event": "fsync_dir", "dev": 1, "ino": inode,
                           "entries": [{"name": name, "ino": inode + 1, "type": "dir"} for name in ("a", "b")]})
        with self.assertRaisesRegex(ValueError, "traversal"):
            model.durable_image(events)

    def test_refusals_and_materialize(self):
        with tempfile.TemporaryDirectory() as temporary:
            destination = Path(temporary) / "image"
            model.materialize({"nested/file": b"data"}, destination)
            self.assertEqual(model.read_tree(destination), {"nested/file": b"data"})
            with self.assertRaises(ValueError):
                model.materialize({}, destination)
            with self.assertRaises(ValueError):
                model.materialize({"../escape": b""}, Path(temporary) / "bad")
            with self.assertRaises(ValueError):
                model.materialize({"a": b"file", "a/b": b"conflict"}, Path(temporary) / "collision")
            self.assertFalse((Path(temporary) / "collision").exists())
            with self.assertRaises(ValueError):
                model.materialize({"x/" * 33 + "leaf": b""}, Path(temporary) / "deep")
            self.assertFalse((Path(temporary) / "deep").exists())
            try:
                (destination / "link").symlink_to(destination / "nested/file")
            except OSError:
                self.assertFalse((destination / "link").exists())
            else:
                with self.assertRaises((ValueError, OSError)):
                    model.read_tree(destination)
        with self.assertRaises(ValueError):
            model.durable_image([{"seq": 1, "event": "error"}])
        with self.assertRaises(ValueError):
            model.durable_image([root(), directory_event(2, [("../escape", 2)])])


class ShimTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.base = Path(cls.temporary.name)
        cls.library, cls.reason = runner.build_shim(cls.base, HANG_GUARD_SECONDS)
        if cls.library is None and sys.platform.startswith("linux") and shutil.which("cc"):
            raise RuntimeError(cls.reason)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def observe(self, script, killed=False):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            save = base / "save"
            save.mkdir()
            blobs = base / "blobs"
            blobs.mkdir()
            log = base / "events.jsonl"
            env = dict(os.environ, LD_PRELOAD=str(self.library), LUM_RQ_DIR=str(save),
                       LUM_PL_LOG=str(log), LUM_PL_BLOBS=str(blobs))
            result = runner.child([sys.executable, "-I", "-B", "-c", script], env=env,
                                  cwd=save, timeout=HANG_GUARD_SECONDS, output=base / "child.log")
            self.assertEqual(result["returncode"], -runner.KILL_SIGNAL if killed else 0,
                             (base / "child.log").read_bytes())
            return model.load_events([log], blobs)

    def test_real_fsync_rename_append_and_sigkill(self):
        if self.library is None:
            self.assertTrue("Linux" in self.reason or "missing cc" in self.reason)
            self.assertIsNone(runner.build_shim(self.base, HANG_GUARD_SECONDS)[0])
            return
        events = self.observe(
            "import os,signal; "
            "f=os.open('old',os.O_CREAT|os.O_RDWR,0o600); os.write(f,b'flushed'); os.fsync(f); "
            "d=os.open('.',os.O_RDONLY|os.O_DIRECTORY); os.fsync(d); "
            "os.rename('old','new'); os.write(f,b'not-durable'); "
            "\ndef step_hook(): os.kill(os.getpid(),signal.SIGKILL)\nstep_hook()", killed=True)
        self.assertEqual(model.durable_image(events), {"old": b"flushed"})
        self.assertTrue(any(event["event"] == "create" for event in events))

    def test_real_unsynced_namespace(self):
        if self.library is None:
            self.assertTrue("Linux" in self.reason or "missing cc" in self.reason)
            self.assertIsNone(runner.build_shim(self.base, HANG_GUARD_SECONDS)[0])
            return
        events = self.observe("import os; f=os.open('member',os.O_CREAT|os.O_RDWR,0o600); os.write(f,b'data'); os.fsync(f); os.close(f)")
        self.assertEqual(model.durable_image(events), {})

    def test_cut_before_first_flush_still_binds_root(self):
        if self.library is None:
            self.skipTest(self.reason)
        events = self.observe("import os,signal; os.kill(os.getpid(),signal.SIGKILL)", killed=True)
        self.assertEqual([event["event"] for event in events], ["root"])

    def test_one_directory_failure_preserves_file_flush_and_retry(self):
        if self.library is None:
            self.skipTest(self.reason)
        events = self.observe(
            "import ctypes,errno,os; f=os.open('member',os.O_CREAT|os.O_WRONLY,0o600); "
            "d=os.open('.',os.O_RDONLY|os.O_DIRECTORY); "
            "ctypes.CDLL(None).lum_pl_fail_next_directory_sync(); "
            "os.write(f,b'payload'); os.fsync(f); os.close(f)\n"
            "try: os.fsync(d)\nexcept OSError as e: assert e.errno==errno.EIO\n"
            "else: raise AssertionError('directory failure missed')\n"
            "os.fsync(d); os.close(d)")
        self.assertEqual(sum(e["event"] == "fsync_dir" for e in events), 1)
        self.assertEqual(model.durable_image(events), {"member": b"payload"})

    def test_silent_when_unset_and_errors_preserved(self):
        if self.library is None:
            self.assertTrue("Linux" in self.reason or "missing cc" in self.reason)
            self.assertIsNone(runner.build_shim(self.base, HANG_GUARD_SECONDS)[0])
            return
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary) / "child.log"
            result = runner.child([sys.executable, "-I", "-B", "-c",
                                   "import os;\ntry: os.fsync(999999)\nexcept OSError as e: assert e.errno == 9\nelse: raise AssertionError('accepted invalid fd')"],
                                  env={key: value for key, value in dict(os.environ, LD_PRELOAD=str(self.library)).items()
                                       if not key.startswith("LUM_PL_")},
                                  cwd=temporary, timeout=HANG_GUARD_SECONDS, output=output)
            self.assertEqual(result["returncode"], 0, output.read_bytes())

    def test_real_openat_mkdirat_and_fdatasync(self):
        if self.library is None:
            self.assertTrue("Linux" in self.reason or "missing cc" in self.reason)
            return
        events = self.observe("import os; d=os.open('.',os.O_RDONLY|os.O_DIRECTORY); "
                              "os.mkdir('nested',dir_fd=d); n=os.open('nested',os.O_RDONLY|os.O_DIRECTORY,dir_fd=d); "
                              "f=os.open('member',os.O_CREAT|os.O_WRONLY,0o600,dir_fd=n); os.write(f,b'bytes'); "
                              "os.fdatasync(f); os.close(f); os.fsync(n); os.fsync(d); os.close(n); os.close(d)")
        self.assertEqual(model.durable_image(events), {"nested/member": b"bytes"})
        self.assertGreaterEqual(sum(item["event"] == "create" for item in events), 2)

    def test_real_oversized_file_refuses_observation(self):
        if self.library is None:
            self.assertTrue("Linux" in self.reason or "missing cc" in self.reason)
            return
        with self.assertRaisesRegex(ValueError, "too_large"):
            self.observe("import os; f=os.open('large',os.O_CREAT|os.O_RDWR,0o600); "
                         "os.ftruncate(f,17*1024*1024); os.fsync(f); os.close(f)")

    def test_log_input_refusals(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            log = base / "events"
            for data in (b'{"seq":1', b'{"event":"error","reason":"too_large"}\n',
                         b'{"seq":1,"event":"fsync_file","size":1,"blob":"../escape"}\n'):
                log.write_bytes(data)
                with self.subTest(data=data), self.assertRaises((ValueError, KeyError)):
                    model.load_events([log], base)


if __name__ == "__main__":
    unittest.main()
