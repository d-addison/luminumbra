"""Fault injection for publication; native compiler acceptance is a separate lane."""
from contextlib import ExitStack
import errno
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import zipfile
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from luminumbra_author import service as service_module
from luminumbra_author import locking as locking_module
from luminumbra_author import process as process_module
from luminumbra_author.__main__ import dispatch
from luminumbra_author.contracts import (ASSET, PROFILE, PREFAB_PROFILE, TOOLCHAIN, Refusal, atomic_json,
                                         canonical, digest, read_json, validate_asset)
from luminumbra_author.formats import mesh_info, clip_info, validate_glb
from luminumbra_author.locking import ProjectLock, WindowsFileLock
from luminumbra_author.service import BuildService, TERMINAL
from package import build as package_build
sys.path.insert(0, str(Path(__file__).resolve().parents[5] / "tools/ci"))
from fault_paths import same_path
from hang_guard import HANG_GUARD_SECONDS


def glb(document=None):
    document = document or {"asset": {"version": "2.0"}, "scenes": [{"nodes": []}]}
    payload = canonical(document)
    payload += b" " * (-len(payload) % 4)
    return struct.pack("<4sIIII", b"glTF", 2, 20 + len(payload), len(payload), 0x4e4f534a) + payload


def triangle(count=1):
    # Independent known wire fixture: repeated triangles, 3 vertices, no skin.
    header = struct.pack("<4sII4f", b"LMSH", 3, count * 3, 0.5, 0.5, 0, 0.7071068)
    vertices = b"".join(struct.pack("<8f", x, y, 0, 0, 0, 1, x, y)
                        for x, y in ((0, 0), (1, 0), (0, 1)))
    return header + vertices + struct.pack("<3I", 0, 1, 2) * count


class FileLockBackend:
    """Inject handle ownership and release failures without host dependencies."""
    def __init__(self):
        self.owners = {}
        self.attempts = []
        self.release_threads = []
        self.release_error = None

    def acquire(self, stream):
        self.attempts.append(stream)
        key = Path(stream.name).resolve()
        if key in self.owners:
            raise BlockingIOError(errno.EAGAIN, "Project is locked")
        self.owners[key] = stream

    def release(self, stream):
        if self.release_error is not None:
            raise self.release_error
        key = Path(stream.name).resolve()
        if self.owners.get(key) is not stream:
            raise OSError("Handle does not own the lock")
        del self.owners[key]
        self.release_threads.append(threading.get_ident())


class Locking(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.project = Path(self.temp.name)
        self.lockfile = self.project / "session.lock"
        self.backend = FileLockBackend()

    def open(self, backend=None):
        lock = ProjectLock(self.project, self.lockfile,
                           backend=self.backend if backend is None else backend)
        self.addCleanup(lock.close)
        return lock

    def windows_kernel(self):
        kernel = SimpleNamespace(CreateMutexW=Mock(return_value=41),
                                 CloseHandle=Mock(return_value=True))
        for replacement in (
                patch.object(locking_module.ctypes, "WinDLL", return_value=kernel, create=True),
                patch.object(locking_module.ctypes, "get_last_error", return_value=0, create=True)):
            replacement.start()
            self.addCleanup(replacement.stop)
        return kernel

    def test_windows_migration_marker_matches_legacy_name_and_is_not_thread_owned(self):
        kernel = self.windows_kernel()
        marker = locking_module.WindowsMigrationLock(self.project)
        marker.acquire()
        identity = digest(os.path.normcase(str(self.project.resolve())).encode("utf-8"))
        kernel.CreateMutexW.assert_called_once_with(None, False, "Local\\LuminumbraAuthorBuild_" + identity)
        errors = []
        def close():
            try:
                marker.close()
            except Exception as error:
                errors.append(error)
        thread = threading.Thread(target=close, daemon=True)
        self.addCleanup(thread.join, HANG_GUARD_SECONDS)
        thread.start()
        thread.join(timeout=HANG_GUARD_SECONDS)
        self.assertFalse(thread.is_alive())
        self.assertEqual(errors, [])
        marker.close()
        kernel.CloseHandle.assert_called_once_with(41)
        self.assertIsNone(marker.handle)

    def test_windows_migration_refuses_existing_mutex_and_closes_failed_handle(self):
        kernel = self.windows_kernel()
        marker = locking_module.WindowsMigrationLock(self.project)
        with patch.object(locking_module.ctypes, "get_last_error", return_value=183):
            with self.assertRaises(BlockingIOError):
                marker.acquire()
        kernel.CloseHandle.assert_called_once_with(41)
        self.assertIsNone(marker.handle)
        kernel.CreateMutexW.return_value = None
        with self.assertRaisesRegex(OSError, "Cannot create"):
            marker.acquire()
        kernel.CloseHandle.assert_called_once_with(41)

    def test_windows_file_lock_retains_marker_until_unlock_and_retries_handle_close(self):
        kernel = self.windows_kernel()
        runtime = SimpleNamespace(LK_NBLCK=1, LK_UNLCK=0, locking=Mock())
        with patch.dict(sys.modules, msvcrt=runtime):
            lock = self.open(WindowsFileLock(self.project))
            def close(handle):
                runtime.locking.assert_called_with(lock.stream.fileno(), runtime.LK_UNLCK, 1)
                return False
            kernel.CloseHandle.side_effect = close
            with self.assertRaisesRegex(OSError, "Cannot close"):
                lock.close()
            self.assertFalse(lock.closed)
            self.assertFalse(lock.stream.closed)
            self.assertEqual(lock.backend.migration.handle, 41)
            kernel.CloseHandle.side_effect = None
            lock.close()
            self.assertTrue(lock.closed)
            self.assertIsNone(lock.backend.migration.handle)
            self.assertEqual(runtime.locking.call_count, 2)

    def test_windows_legacy_contention_closes_file_handle(self):
        kernel = self.windows_kernel()
        backend = WindowsFileLock(self.project)
        runtime = SimpleNamespace(LK_NBLCK=1, LK_UNLCK=0, locking=Mock())
        streams = []
        def acquire(stream):
            streams.append(stream)
            WindowsFileLock.acquire(backend, stream)
        with patch.dict(sys.modules, msvcrt=runtime), \
             patch.object(locking_module.ctypes, "get_last_error", return_value=183), \
             patch.object(backend, "acquire", side_effect=acquire):
            with self.assertRaises(BlockingIOError):
                self.open(backend)
        self.assertEqual(len(streams), 1)
        self.assertTrue(streams[0].closed)
        kernel.CloseHandle.assert_called_once_with(41)

    def close_from_threads(self, lock, count=1):
        errors = []
        ready = threading.Barrier(count + 1)
        def close():
            try:
                ready.wait(timeout=HANG_GUARD_SECONDS)
                lock.close()
            except Exception as error:
                errors.append(error)
        threads = [threading.Thread(target=close, daemon=True) for _ in range(count)]
        started, released = [], False
        try:
            for thread in threads:
                thread.start()
                started.append(thread)
            ready.wait(timeout=HANG_GUARD_SECONDS)
            released = True
        finally:
            if not released:
                ready.abort()
            with ExitStack() as cleanup:
                def join(thread):
                    thread.join(timeout=HANG_GUARD_SECONDS)
                    self.assertFalse(thread.is_alive())
                for thread in started:
                    cleanup.callback(join, thread)
        self.assertEqual(errors, [])

    def test_cross_thread_release_and_double_close(self):
        owner_thread = threading.get_ident()
        lock = self.open()
        self.close_from_threads(lock)
        lock.close()
        self.assertTrue(lock.closed)
        self.assertTrue(lock.stream.closed)
        self.assertEqual(len(self.backend.release_threads), 1)
        self.assertNotEqual(self.backend.release_threads[0], owner_thread)
        self.open()

    def test_concurrent_close_releases_once(self):
        lock = self.open()
        self.close_from_threads(lock, count=4)
        self.assertEqual(len(self.backend.release_threads), 1)
        self.open()

    def test_contention_closes_only_the_failed_handle(self):
        lock = self.open()
        with self.assertRaises(BlockingIOError):
            self.open()
        self.assertTrue(self.backend.attempts[-1].closed)
        self.assertFalse(lock.stream.closed)
        self.assertEqual(self.backend.release_threads, [])
        lock.close()
        self.open()

    def test_release_error_propagates_and_can_be_retried(self):
        lock = self.open()
        error = OSError("Injected unlock failure")
        self.backend.release_error = error
        try:
            with self.assertRaises(OSError) as caught:
                lock.close()
            self.assertIs(caught.exception, error)
            self.assertFalse(lock.closed)
            self.assertFalse(lock.stream.closed)
            with self.assertRaises(BlockingIOError):
                self.open()
        finally:
            self.backend.release_error = None
        self.close_from_threads(lock)
        lock.close()
        self.assertEqual(len(self.backend.release_threads), 1)
        self.open()

    def test_handle_close_error_propagates_without_unlocking_twice(self):
        lock = self.open()
        with patch.object(lock.stream, "close", side_effect=OSError("Injected close failure")):
            with self.assertRaisesRegex(OSError, "Injected close failure"):
                lock.close()
        self.assertFalse(lock.closed)
        lock.close()
        self.assertTrue(lock.closed)
        self.assertEqual(len(self.backend.release_threads), 1)

    def test_windows_backend_uses_nonblocking_byte_zero_and_surfaces_errors(self):
        self.windows_kernel()
        runtime = SimpleNamespace(LK_NBLCK=1, LK_UNLCK=0)
        calls = []
        def locking(fd, mode, size):
            calls.append((fd, mode, size, stream.tell()))
        runtime.locking = locking
        with self.lockfile.open("a+b") as stream, patch.dict(sys.modules, msvcrt=runtime):
            stream.seek(23)
            backend = WindowsFileLock(self.project)
            backend.acquire(stream)
            stream.seek(42)
            backend.release(stream)
            self.assertEqual(calls, [(stream.fileno(), 1, 1, 0), (stream.fileno(), 0, 1, 0)])
            backend.acquire(stream)
            with patch.object(runtime, "locking", side_effect=OSError(errno.EACCES, "Locked")):
                with self.assertRaises(BlockingIOError):
                    backend.acquire(stream)
                with self.assertRaises(PermissionError):
                    backend.release(stream)
            error = OSError(errno.EBADF, "Invalid handle")
            with patch.object(runtime, "locking", side_effect=error):
                with self.assertRaises(OSError) as caught:
                    backend.acquire(stream)
                self.assertIs(caught.exception, error)
            backend.release(stream)

    @unittest.skipUnless(os.name == "nt", "Windows file locking")
    def test_windows_lock_releases_from_another_thread(self):
        lock = self.open(WindowsFileLock(self.project))
        with self.assertRaises(BlockingIOError):
            self.open(WindowsFileLock(self.project))
        self.close_from_threads(lock)
        lock.close()
        self.open(WindowsFileLock(self.project))

    @unittest.skipUnless(os.name == "nt", "Windows file locking")
    def test_windows_lock_contends_with_another_process(self):
        lock = self.open(WindowsFileLock(self.project))
        script = """
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from luminumbra_author.locking import ProjectLock
project = Path(sys.argv[2])
try:
    lock = ProjectLock(project, project / 'session.lock')
except BlockingIOError:
    sys.exit(2)
lock.close()
"""
        command = [sys.executable, "-I", "-B", "-c", script,
                   str(Path(__file__).resolve().parents[1]), str(self.project)]
        result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
        self.assertEqual(result.returncode, 2, result.stderr)
        legacy_script = """
import ctypes
from ctypes import wintypes
import hashlib
import os
from pathlib import Path
import sys
project = Path(sys.argv[2])
kernel = ctypes.WinDLL('kernel32', use_last_error=True)
kernel.CreateMutexW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR]
kernel.CreateMutexW.restype = wintypes.HANDLE
kernel.CloseHandle.argtypes = [wintypes.HANDLE]
kernel.CloseHandle.restype = wintypes.BOOL
kernel.ReleaseMutex.argtypes = [wintypes.HANDLE]
kernel.ReleaseMutex.restype = wintypes.BOOL
identity = hashlib.sha256(os.path.normcase(str(project.resolve())).encode('utf-8')).hexdigest()
handle = kernel.CreateMutexW(None, True, 'Local\\\\LuminumbraAuthorBuild_' + identity)
error = ctypes.get_last_error()
if not handle:
    raise ctypes.WinError(error)
if error != 183:
    kernel.ReleaseMutex(handle)
kernel.CloseHandle(handle)
sys.exit(2 if error == 183 else 0)
"""
        legacy_command = [sys.executable, "-I", "-B", "-c", legacy_script, command[-2], command[-1]]
        result = subprocess.run(legacy_command, capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
        self.assertEqual(result.returncode, 2, result.stderr)
        lock.close()
        result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run(legacy_command, capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
        self.assertEqual(result.returncode, 0, result.stderr)
        # Hold the exact older service mutex and probe from a new process.
        marker = locking_module.WindowsMigrationLock(self.project)
        handle = marker.kernel.CreateMutexW(None, True, marker.name)
        self.assertTrue(handle)
        try:
            result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
            self.assertEqual(result.returncode, 2, result.stderr)
        finally:
            marker.kernel.ReleaseMutex.argtypes = [locking_module.wintypes.HANDLE]
            marker.kernel.ReleaseMutex.restype = locking_module.wintypes.BOOL
            marker.kernel.ReleaseMutex(handle)
            marker.kernel.CloseHandle(handle)
        self.open(WindowsFileLock(self.project))

    @unittest.skipUnless(os.name == "nt", "Windows file locking")
    def test_windows_process_exit_releases_lock(self):
        script = """
import os
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from luminumbra_author.locking import ProjectLock
project = Path(sys.argv[2])
lock = ProjectLock(project, project / 'session.lock')
os._exit(7)
"""
        result = subprocess.run([sys.executable, "-I", "-B", "-c", script,
                                 str(Path(__file__).resolve().parents[1]), str(self.project)],
                                capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
        self.assertEqual(result.returncode, 7, result.stderr)
        self.open(WindowsFileLock(self.project))


class Project(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.project = self.root / "project"
        self.project.mkdir()
        self.tools = self.root / "installed"
        self.tools.mkdir()
        (self.tools / "processor").write_bytes(b"Unit test compiler stand-in, never executed.")
        self.toolchain = self.tools / "toolchain.json"
        atomic_json(self.toolchain, {"schema": TOOLCHAIN, "id": "test.compiler",
                    "processor": "processor", "files": {"processor": digest((self.tools / "processor").read_bytes())}})
        self.asset = {"schema": ASSET, "profile": PROFILE, "asset_id": "test.triangle", "revision": 1,
                      "source": "triangle.glb", "dependencies": ["source.blend"],
                      "exporter": {"id": "test.fixture", "sha256": digest(b"fixture")}}
        atomic_json(self.project / "asset.json", self.asset)
        (self.project / "triangle.glb").write_bytes(glb())
        (self.project / "source.blend").write_bytes(b"dependency, never interpreted or executed")

    def open(self):
        service = BuildService(self.project, self.toolchain)
        self.addCleanup(service.close)
        return service

    def compile_valid(self, job_id, source, outputs, emit_lods, max_tris=None):
        (outputs / "asset.lmesh").write_bytes(triangle())

    def wait(self, service, job):
        deadline = time.monotonic() + HANG_GUARD_SECONDS
        while time.monotonic() < deadline:
            result = service.status(job["job_id"])
            if result["status"] in TERMINAL:
                return result
            time.sleep(0.005)
        self.fail("Build did not reach a terminal state")

    def success(self, service):
        with patch.object(service, "_compile", side_effect=self.compile_valid):
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertEqual(result["status"], "succeeded", result)
        return result

    def test_compiles_snapshot_and_retains_both_generations(self):
        service = self.open()
        first = self.success(service)
        first_manifest = service.generation(first["job_id"])
        second = self.success(service)
        self.assertNotEqual(first["job_id"], second["job_id"])
        self.assertEqual(first["build_identity"], second["build_identity"])
        self.assertEqual(first_manifest, service.generation(first["job_id"]))
        self.assertEqual(service.current()["job_id"], second["job_id"])
        self.assertEqual(second["outputs"]["asset.lmesh"]["triangles"], 1)
        self.assertEqual(second["outputs"]["asset.lmesh"]["bytes"], 136)
        self.assertFalse(second["rendered"])
        self.assertFalse(service.capabilities()["engine_preview"])

    def test_dependency_changes_build_identity(self):
        service = self.open()
        first = self.success(service)
        (self.project / "source.blend").write_bytes(b"new source dependency")
        second = self.success(service)
        self.assertNotEqual(first["build_identity"], second["build_identity"])

    def test_max_tris_contract_bounds_and_types(self):
        for cap in (64, 1_000_000):
            with self.subTest(cap=cap):
                document = {**self.asset, "settings": {"emit_lods": True, "max_tris": cap}}
                before = canonical(document)
                self.assertIs(validate_asset(document), document)
                self.assertEqual(canonical(document), before)
        service = self.open()
        for cap in (63, 1_000_001, True, False, 64.0, "64", None, [], {}, -1, 10**400):
            with self.subTest(cap=cap):
                atomic_json(self.project / "asset.json", {**self.asset, "settings": {"max_tris": cap}})
                with self.assertRaises(Refusal) as caught:
                    service.validate("asset.json")
                self.assertEqual(caught.exception.finding["rule_id"], "settings.invalid")
                self.assertEqual(caught.exception.finding["field"], "settings.max_tris")
                with patch.object(service, "_compile") as compiler:
                    result = self.wait(service, service.submit("asset.json", 1))
                self.assertEqual(result["status"], "failed", result)
                self.assertEqual(result["findings"][0]["rule_id"], "settings.invalid")
                compiler.assert_not_called()
                self.assertIsNone(service.current())

    def test_max_tris_exact_compiler_arguments(self):
        service = self.open()
        source, outputs = self.root / "input.glb", self.root / "outputs"
        for emit_lods, cap, arguments in (
                (False, None, []), (True, None, ["--emit-lods"]),
                (False, 64, ["--max-tris", "64"]),
                (True, 1_000_000, ["--emit-lods", "--max-tris", "1000000"])):
            with self.subTest(emit_lods=emit_lods, cap=cap), patch.object(service, "_invoke") as invoke:
                service._compile("unused", source, outputs, emit_lods, cap)
                invoke.assert_called_once_with("unused", source, outputs / "asset.lmesh", arguments)

    def test_compile_receipt_failure_closes_pipe_and_reaps_supervisor(self):
        service = self.open()
        job_id = "1" * 32
        service.jobs[job_id] = {"job_id": job_id, "status": "compiling"}
        failure = OSError("Injected engine receipt publication failure")
        spawn = subprocess.Popen
        workers = []

        def supervisor(*args, **kwargs):
            worker = spawn([sys.executable, "-I", "-B", "-c",
                            "import sys; sys.stdin.buffer.read()"],
                           stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
            workers.append(worker)
            return worker

        def save(job):
            self.assertIs(job["engine_executed"], True)
            self.assertIsNone(workers[0].poll())
            raise failure

        try:
            with patch.object(service_module.subprocess, "Popen", side_effect=supervisor), \
                 patch.object(service, "_save", side_effect=save):
                with self.assertRaises(OSError) as caught:
                    service._invoke(job_id, self.root / "input.glb",
                                    self.root / "outputs" / "asset.lmesh", [])
            self.assertIs(caught.exception, failure)
            self.assertEqual(len(workers), 1)
            self.assertTrue(workers[0].stdin.closed)
            self.assertEqual(workers[0].returncode, 0)
        finally:
            for worker in workers:
                with ExitStack() as cleanup:
                    if os.name == 'nt': cleanup.callback(worker._handle.Close)
                    cleanup.callback(worker.stdin.close)
                    cleanup.callback(worker.wait, timeout=HANG_GUARD_SECONDS)
                    if worker.poll() is None:
                        worker.kill()

    def test_compile_receipt_failure_preserves_error_through_cleanup_failures(self):
        service = self.open()
        service.jobs["unused"] = {"job_id": "unused", "status": "compiling"}
        failure = OSError("Injected engine receipt publication failure")
        for phase in ("close", "wait", "kill", "reap", "timeout"):
            with self.subTest(phase=phase):
                worker = Mock()
                if phase == "close":
                    worker.stdin.close.side_effect = OSError("Injected pipe close failure")
                elif phase == "wait":
                    worker.wait.side_effect = [OSError("Injected wait failure"), 0]
                else:
                    worker.wait.side_effect = [subprocess.TimeoutExpired("supervisor", 10),
                                              OSError("Injected reap failure") if phase == "reap" else 0]
                    if phase == "kill":
                        worker.kill.side_effect = OSError("Injected kill failure")
                with patch.object(service_module.subprocess, "Popen", return_value=worker), \
                     patch.object(service, "_save", side_effect=failure):
                    with self.assertRaises(OSError) as caught:
                        service._invoke("unused", self.root / "input.glb",
                                        self.root / "outputs" / "asset.lmesh", [])
                self.assertIs(caught.exception, failure)
                worker.stdin.close.assert_called_once_with()
                self.assertEqual(worker.wait.call_args_list[0].kwargs, {"timeout": 10})
                if phase in ("wait", "kill", "reap", "timeout"):
                    worker.kill.assert_called_once_with()
                    self.assertEqual(worker.wait.call_count, 2)
                    self.assertEqual(worker.wait.call_args.kwargs, {"timeout": 10})

    def test_compile_deadline_setup_failure_closes_and_reaps_supervisor(self):
        service = self.open()
        failure = RuntimeError("Injected deadline setup failure")
        worker = Mock()
        with patch.object(service_module.subprocess, "Popen", return_value=worker), \
             patch.object(service, "_change"), \
             patch.object(service_module.time, "monotonic", side_effect=failure):
            with self.assertRaises(RuntimeError) as caught:
                service._invoke("unused", self.root / "input.glb",
                                self.root / "outputs" / "asset.lmesh", [])
        self.assertIs(caught.exception, failure)
        worker.stdin.close.assert_called_once_with()
        worker.wait.assert_called_once_with(timeout=10)

    def test_compile_success_still_reaps_after_pipe_close_failure(self):
        service = self.open()
        failure = OSError("Injected pipe close failure")
        worker = Mock(returncode=0)
        worker.poll.return_value = 0
        worker.stdin.close.side_effect = failure
        with patch.object(service_module.subprocess, "Popen", return_value=worker), \
             patch.object(service, "_change"), \
             patch.object(service_module, "read_json", return_value={
                 "timed_out": False, "cancelled": False, "returncode": 0}):
            with self.assertRaises(OSError) as caught:
                service._invoke("unused", self.root / "input.glb",
                                self.root / "outputs" / "asset.lmesh", [])
        self.assertIs(caught.exception, failure)
        worker.wait.assert_called_once_with(timeout=10)

    def test_shutdown_retains_project_until_failed_receipt_supervisor_is_reaped(self):
        service = self.open()
        waiting, release, shutdown = (threading.Event() for _ in range(3))
        worker = Mock(returncode=None)
        worker.stdin.closed = False
        failure = OSError("Injected engine receipt publication failure")
        save, executor_shutdown = service._save, service.executor.shutdown
        errors = []

        def close_pipe():
            worker.stdin.closed = True

        def reap(*, timeout):
            self.assertTrue(worker.stdin.closed)
            waiting.set()
            self.assertTrue(release.wait(HANG_GUARD_SECONDS))
            worker.returncode = 0
            return 0

        def publish(job):
            if job.get("engine_executed") and job["status"] == "compiling":
                raise failure
            save(job)

        def stop_executor(*args, **kwargs):
            shutdown.set()
            return executor_shutdown(*args, **kwargs)

        def close_service():
            try:
                service.close()
            except BaseException as error:
                errors.append(error)

        worker.stdin.close.side_effect = close_pipe
        worker.wait.side_effect = reap
        closer = threading.Thread(target=close_service, daemon=True)
        with patch.object(service_module.subprocess, "Popen", return_value=worker), \
             patch.object(service, "_save", side_effect=publish), \
             patch.object(service.executor, "shutdown", side_effect=stop_executor):
            try:
                job = service.submit("asset.json", 1)
                self.assertTrue(waiting.wait(HANG_GUARD_SECONDS), "Supervisor cleanup never acquired ownership")
                closer.start()
                self.assertTrue(shutdown.wait(HANG_GUARD_SECONDS))
                self.assertTrue(closer.is_alive())
                self.assertFalse(service.project_lock.closed)
                self.assertIsNone(worker.returncode)
                with self.assertRaises(Refusal) as caught:
                    BuildService(self.project, self.toolchain)
                self.assertEqual(caught.exception.finding["rule_id"], "session.busy")
            finally:
                release.set()
                if closer.ident is not None:
                    closer.join(timeout=HANG_GUARD_SECONDS)
                service.close()
        self.assertFalse(closer.is_alive())
        self.assertEqual(errors, [])
        self.assertEqual(worker.returncode, 0)
        self.assertTrue(service.project_lock.closed)
        result = service.status(job["job_id"])
        self.assertEqual(result["status"], "failed")
        self.assertEqual(result["findings"], [Refusal("job.failed", str(failure)).finding])
        self.open()

    def test_max_tris_actual_count_and_failed_publication(self):
        service = self.open()
        previous = self.success(service)
        pointer_path = service.root / "current.json"
        pointer = pointer_path.read_bytes()
        generation = service.root / "generations" / previous["job_id"]
        retained = {path.name: path.read_bytes() for path in generation.iterdir()}
        self.asset["settings"] = {"max_tris": 64}
        atomic_json(self.project / "asset.json", self.asset)
        for count in (65, 63, 64):
            def compile_count(job_id, source, outputs, emit_lods, max_tris):
                self.assertFalse(emit_lods)
                self.assertEqual(max_tris, 64)
                (outputs / "asset.lmesh").write_bytes(triangle(count))
                if count > 64:
                    (outputs / "asset.lod1.lmesh").write_bytes(triangle(32))
                    (outputs / "asset.walk.lanim").write_bytes(b"unpublished animation output")
            with self.subTest(count=count), patch.object(service, "_compile", side_effect=compile_count):
                result = self.wait(service, service.submit("asset.json", 1))
            self.assertEqual(result["settings"], {"max_tris": 64})
            self.assertEqual(read_json(service.root / "jobs" / result["job_id"] / "receipt.json"), result)
            if count > 64:
                self.assertEqual(result["status"], "failed", result)
                self.assertEqual(result["findings"][0]["rule_id"], "output.budget_exceeded")
                self.assertEqual(result["findings"][0]["field"], "asset.lmesh")
                self.assertEqual(pointer_path.read_bytes(), pointer)
                self.assertFalse((service.root / "generations" / result["job_id"]).exists())
                job = service.root / "jobs" / result["job_id"]
                self.assertFalse((job / "outputs").exists())
                self.assertEqual((job / "source.glb").read_bytes(), (self.project / "triangle.glb").read_bytes())
                self.assertEqual({path.name for path in (job / "inputs").iterdir()},
                                 set(result["input_hashes"].values()))
                for name, expected in result["input_hashes"].items():
                    self.assertEqual((job / "inputs" / expected).read_bytes(), (self.project / name).read_bytes())
            else:
                self.assertEqual(result["status"], "succeeded", result)
                self.assertEqual(result["outputs"]["asset.lmesh"]["triangles"], count)
                self.assertEqual(service.current()["job_id"], result["job_id"])
            self.assertEqual({path.name: path.read_bytes() for path in generation.iterdir()}, retained)

    def assert_cleanup_link_refusal(self, component, make_link):
        service = self.open()
        previous = self.success(service)
        pointer = (service.root / "current.json").read_bytes()
        generation = service.root / "generations" / previous["job_id"]
        retained = {path.name: path.read_bytes() for path in generation.iterdir()}
        external = self.root / "outside-staging"
        self.asset["settings"] = {"max_tris": 64}
        atomic_json(self.project / "asset.json", self.asset)
        canary = triangle(1)

        cleanup_outputs = service._cleanup_outputs
        cleanup_outcome = {}
        restoration_errors = []

        def compile_over(job_id, source, outputs, emit_lods, max_tris):
            (outputs / "asset.lmesh").write_bytes(triangle(65))

        def cleanup_replaced(job_id, output_identity):
            # Establish the budget refusal before attacking cleanup. A swap in
            # _compile is rejected by the no-follow reader before count checks.
            outputs = service.root / "jobs" / job_id / "outputs"
            target = outputs.parent if component == "job" else outputs
            backup = self.root / "owned-staging"
            target.rename(backup)
            shutil.copytree(backup, external)
            external_outputs = external / "outputs" if component == "job" else external
            (external_outputs / "asset.lod1.lmesh").write_bytes(canary)
            make_link(target, external)
            try:
                cleanup_outcome["return"] = cleanup_outputs(job_id, output_identity)
            except Exception as error:
                cleanup_outcome["error"] = error
                raise
            finally:
                # Restore owned ancestry before the failure receipt is saved;
                # receipt publication must never follow the external link.
                # Teardown errors must not fabricate a cleanup refusal.
                try:
                    if os.path.lexists(target):
                        info = target.lstat()
                        is_junction = bool(getattr(info, "st_file_attributes", 0) & 0x400)
                        if target.is_symlink() or is_junction:
                            (target.rmdir if os.name == "nt" else target.unlink)()
                    backup.rename(target)
                except Exception as error:
                    restoration_errors.append(error)

        with patch.object(service, "_compile", side_effect=compile_over), \
                patch.object(service, "_cleanup_outputs", side_effect=cleanup_replaced) as cleanup:
            result = self.wait(service, service.submit("asset.json", 1))
        cleanup.assert_called_once()
        self.assertEqual(restoration_errors, [], "Staging ownership restoration failed")
        self.assertNotIn("return", cleanup_outcome, "Real cleanup returned normally")
        self.assertIsInstance(cleanup_outcome.get("error"), Refusal)
        self.assertEqual(cleanup_outcome["error"].finding["rule_id"], "output.cleanup_refused")
        self.assertEqual(result["status"], "failed", result)
        self.assertEqual(result["findings"][0]["rule_id"], "output.budget_exceeded")
        self.assertEqual(result["cleanup_findings"][0]["rule_id"], "output.cleanup_refused")
        self.assertEqual(read_json(service.root / "jobs" / result["job_id"] / "receipt.json"), result)
        external_outputs = external / "outputs" if component == "job" else external
        self.assertEqual((external_outputs / "asset.lod1.lmesh").read_bytes(), canary)
        self.assertEqual((external_outputs / "asset.lmesh").read_bytes(), triangle(65))
        self.assertEqual((service.root / "current.json").read_bytes(), pointer)
        self.assertEqual({path.name: path.read_bytes() for path in generation.iterdir()}, retained)
        return service

    def directory_symlink(self, link, target):
        try:
            link.symlink_to(target, target_is_directory=True)
        except (OSError, NotImplementedError) as error:
            self.skipTest(f"Directory symlink capability unavailable: {error}")

    def require_directory_symlink(self):
        probe = self.root / "symlink-probe"
        self.directory_symlink(probe, self.project)
        (probe.rmdir if os.name == "nt" else probe.unlink)()

    def test_budget_cleanup_refuses_replaced_job_symlink_and_preserves_outside_canary(self):
        self.require_directory_symlink()
        self.assert_cleanup_link_refusal("job", self.directory_symlink)

    def test_budget_cleanup_refuses_outputs_symlink_and_preserves_outside_canary(self):
        self.require_directory_symlink()
        self.assert_cleanup_link_refusal("outputs", self.directory_symlink)

    def test_cleanup_link_refusal_helper_rejects_link_removal_without_refusal(self):
        self.require_directory_symlink()

        def remove_link(service, job_id, output_identity):
            outputs = service.root / "jobs" / job_id / "outputs"
            (outputs.rmdir if os.name == "nt" else outputs.unlink)()

        with patch.object(BuildService, "_cleanup_outputs", autospec=True,
                          side_effect=remove_link) as cleanup:
            with self.assertRaisesRegex(AssertionError, "Real cleanup returned normally"):
                self.assert_cleanup_link_refusal("outputs", self.directory_symlink)
        cleanup.assert_called_once()

    def test_postcompile_staging_symlink_refuses_before_budget_cleanup(self):
        self.require_directory_symlink()
        service = self.open()
        previous = self.success(service)
        pointer = (service.root / "current.json").read_bytes()
        generation = service.root / "generations" / previous["job_id"]
        retained = {path.name: path.read_bytes() for path in generation.iterdir()}
        self.asset["settings"] = {"max_tris": 64}
        atomic_json(self.project / "asset.json", self.asset)

        for component in ("job", "outputs"):
            with self.subTest(component=component):
                external = self.root / ("outside-postcompile-" + component)
                before = {}

                def compile_replaced(job_id, source, outputs, emit_lods, max_tris):
                    target = outputs.parent if component == "job" else outputs
                    backup = self.root / ("owned-postcompile-" + component)
                    target.rename(backup)
                    shutil.copytree(backup, external)
                    external_outputs = external / "outputs" if component == "job" else external
                    (external_outputs / "asset.lmesh").write_bytes(triangle(65))
                    (external_outputs / "asset.lod1.lmesh").write_bytes(triangle(1))
                    before.update({path.relative_to(external): path.read_bytes()
                                   for path in external.rglob("*") if path.is_file()})
                    self.directory_symlink(target, external)
                    self.addCleanup(target.rmdir if os.name == "nt" else target.unlink)

                with patch.object(service, "_compile", side_effect=compile_replaced), \
                        patch.object(service, "_cleanup_outputs", wraps=service._cleanup_outputs) as cleanup:
                    result = self.wait(service, service.submit("asset.json", 1))
                self.assertEqual(result["status"], "failed", result)
                self.assertEqual(result["findings"][0]["rule_id"], "file.invalid")
                self.assertEqual(result["findings"][0]["message"], "Reparse path")
                cleanup.assert_not_called()
                self.assertNotIn("cleanup_findings", result)
                self.assertEqual({path.relative_to(external): path.read_bytes()
                                  for path in external.rglob("*") if path.is_file()}, before)
                self.assertFalse((service.root / "generations" / result["job_id"]).exists())
                if component == "outputs":
                    self.assertEqual(read_json(service.root / "jobs" / result["job_id"] / "receipt.json"), result)
                self.assertEqual((service.root / "current.json").read_bytes(), pointer)
                self.assertEqual({path.name: path.read_bytes() for path in generation.iterdir()}, retained)

    def test_budget_cleanup_junction_or_reparse_attribute_preserves_outside_canary(self):
        # Exercise a real junction whenever this host can create one, and always
        # exercise the mocked Windows reparse-attribute refusal seam as well.
        target = self.root / "junction-target"
        target.mkdir()
        probe = self.root / "junction-probe"
        service = None
        if os.name == "nt":
            result = subprocess.run(["cmd", "/c", "mklink", "/J", str(probe), str(target)],
                                    capture_output=True, timeout=HANG_GUARD_SECONDS)
            if result.returncode == 0:
                probe.rmdir()

                def junction(link, destination):
                    result = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(destination)],
                                            capture_output=True, timeout=HANG_GUARD_SECONDS)
                    self.assertEqual(result.returncode, 0, result.stderr)

                service = self.assert_cleanup_link_refusal("job", junction)

        if service is None:
            service = self.open()
        external = self.root / "reparse-target" / "outputs"
        external.mkdir(parents=True)
        canary = external / "canary"
        canary.write_bytes(b"outside must survive")
        self.asset["settings"] = {"max_tris": 64}
        atomic_json(self.project / "asset.json", self.asset)
        cleanup = service._cleanup_outputs
        lstat = Path.lstat
        observed = []

        def cleanup_reparse(job_id, output_identity):
            job_path = service.root / "jobs" / job_id

            def reparse(path, *args, **kwargs):
                info = lstat(path, *args, **kwargs)
                if same_path(path, job_path):
                    observed.append(path)
                    return SimpleNamespace(st_mode=info.st_mode, st_dev=info.st_dev, st_ino=info.st_ino,
                                           st_file_attributes=stat.FILE_ATTRIBUTE_REPARSE_POINT)
                return info

            with patch.object(Path, "lstat", reparse):
                cleanup(job_id, output_identity)

        def compile_over(*args):
            (args[2] / "asset.lmesh").write_bytes(triangle(65))

        with patch.object(service, "_compile", side_effect=compile_over), \
                patch.object(service, "_cleanup_outputs", side_effect=cleanup_reparse):
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertTrue(observed, "The mocked reparse-attribute path must execute")
        self.assertEqual(result["findings"][0]["rule_id"], "output.budget_exceeded")
        self.assertEqual(result["cleanup_findings"][0]["rule_id"], "output.cleanup_refused")
        job_path = service.root / "jobs" / result["job_id"]
        self.assertEqual(read_json(job_path / "receipt.json"), result)
        self.assertEqual((job_path / "outputs" / "asset.lmesh").read_bytes(), triangle(65))
        self.assertEqual(canary.read_bytes(), b"outside must survive")

    def test_budget_cleanup_removes_nested_links_without_following_targets(self):
        self.require_directory_symlink()
        service = self.open()
        external = self.root / "outside-tree"
        external.mkdir()
        canary = external / "canary"
        canary.write_bytes(b"outside must survive")
        self.asset["settings"] = {"max_tris": 64}
        atomic_json(self.project / "asset.json", self.asset)
        validate_outputs = service._outputs

        def compile_over(*args):
            (args[2] / "asset.lmesh").write_bytes(triangle(65))

        def validate_and_add_tree(outputs, max_tris):
            try:
                return validate_outputs(outputs, max_tris)
            finally:
                nested = outputs / "nested"
                nested.mkdir()
                (nested / "unpublished").write_bytes(b"owned output")
                self.directory_symlink(nested / "linked-directory", external)
                try:
                    (nested / "linked-file").symlink_to(canary)
                    (nested / "dangling").symlink_to(external / "missing")
                except OSError as error:
                    self.skipTest(f"File symlink capability unavailable: {error}")

        with patch.object(service, "_compile", side_effect=compile_over), \
                patch.object(service, "_outputs", side_effect=validate_and_add_tree):
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertEqual(result["findings"][0]["rule_id"], "output.budget_exceeded")
        self.assertNotIn("cleanup_findings", result)
        job_path = service.root / "jobs" / result["job_id"]
        self.assertFalse((job_path / "outputs").exists())
        self.assertTrue((job_path / "inputs").is_dir())
        self.assertEqual(read_json(job_path / "receipt.json"), result)
        self.assertEqual(canary.read_bytes(), b"outside must survive")

    def test_budget_cleanup_removes_ordinary_nested_directories(self):
        service = self.open()
        self.asset["settings"] = {"max_tris": 64}
        atomic_json(self.project / "asset.json", self.asset)
        cleanup = service._cleanup_outputs

        def cleanup_nested(job_id, output_identity):
            nested = service.root / "jobs" / job_id / "outputs" / "nested" / "child"
            nested.mkdir(parents=True)
            (nested / "unpublished").write_bytes(b"owned output")
            cleanup(job_id, output_identity)

        def compile_over(*args):
            (args[2] / "asset.lmesh").write_bytes(triangle(65))

        with patch.object(service, "_compile", side_effect=compile_over), \
                patch.object(service, "_cleanup_outputs", side_effect=cleanup_nested):
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertEqual(result["findings"][0]["rule_id"], "output.budget_exceeded")
        self.assertNotIn("cleanup_findings", result)
        job_path = service.root / "jobs" / result["job_id"]
        self.assertFalse((job_path / "outputs").exists())
        self.assertTrue((job_path / "inputs").is_dir())
        self.assertEqual(read_json(job_path / "receipt.json"), result)

    def test_budget_cleanup_refuses_ancestor_swap_between_validation_and_open(self):
        self.require_directory_symlink()
        service = self.open()
        external = self.root / "outside-race"
        external.mkdir()
        (external / "outputs").mkdir()
        canary = external / "outputs" / "asset.lmesh"
        canary.write_bytes(triangle(65))
        self.asset["settings"] = {"max_tris": 64}
        atomic_json(self.project / "asset.json", self.asset)
        check_directory = service._check_cleanup_directory
        swapped = []

        def swap_after_check(path, expected):
            info = check_directory(path, expected)
            if path.name == "outputs" and not swapped:
                job_path = path.parent
                job_path.rename(self.root / "owned-before-race")
                self.directory_symlink(job_path, external)
                self.addCleanup(job_path.rmdir if os.name == "nt" else job_path.unlink)
                swapped.append(job_path)
            return info

        def compile_over(*args):
            (args[2] / "asset.lmesh").write_bytes(triangle(65))

        with patch.object(service, "_compile", side_effect=compile_over), \
                patch.object(service, "_check_cleanup_directory", side_effect=swap_after_check):
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertTrue(swapped)
        self.assertEqual(result["findings"][0]["rule_id"], "output.budget_exceeded")
        self.assertEqual(result["cleanup_findings"][0]["rule_id"], "output.cleanup_refused")
        self.assertEqual(canary.read_bytes(), triangle(65))
        self.assertEqual((self.root / "owned-before-race" / "outputs" / "asset.lmesh").read_bytes(), triangle(65))

    @unittest.skipUnless(os.listdir in os.supports_fd and os.open in os.supports_dir_fd,
                         "Descriptor-relative walk is unavailable on this host")
    def test_budget_cleanup_uses_owned_descriptor_after_ancestor_swap_during_walk(self):
        self.require_directory_symlink()
        service = self.open()
        self.asset["settings"] = {"max_tris": 64}
        atomic_json(self.project / "asset.json", self.asset)
        external = self.root / "outside-during-walk"
        owned = self.root / "owned-during-walk"
        listdir = os.listdir
        swapped = []

        def swap_at_walk(path):
            if isinstance(path, int) and not swapped:
                job_path = service.root / "jobs" / next(reversed(service.cleanup_jobs))
                shutil.copytree(job_path, external)
                (external / "outputs" / "asset.lod1.lmesh").write_bytes(triangle(1))
                job_path.rename(owned)
                self.directory_symlink(job_path, external)
                self.addCleanup(job_path.rmdir if os.name == "nt" else job_path.unlink)
                swapped.append(job_path)
            return listdir(path)

        def compile_over(*args):
            (args[2] / "asset.lmesh").write_bytes(triangle(65))

        with patch.object(service, "_compile", side_effect=compile_over), \
                patch("os.listdir", side_effect=swap_at_walk) as walk:
            with patch("os.supports_fd", os.supports_fd | {walk}):
                result = self.wait(service, service.submit("asset.json", 1))
        self.assertTrue(swapped, "Swap must occur after directory descriptors have opened")
        self.assertEqual(result["findings"][0]["rule_id"], "output.budget_exceeded")
        self.assertNotIn("cleanup_findings", result)
        self.assertEqual((external / "outputs" / "asset.lmesh").read_bytes(), triangle(65))
        self.assertEqual((external / "outputs" / "asset.lod1.lmesh").read_bytes(), triangle(1))
        self.assertFalse((owned / "outputs").exists())
        self.assertTrue((owned / "inputs").is_dir())

    def test_max_tris_receipt_and_input_identity(self):
        service = self.open()
        results = []
        for cap in (64, 65, 1_000_000):
            self.asset["settings"] = {"emit_lods": False, "max_tris": cap}
            atomic_json(self.project / "asset.json", self.asset)
            with patch.object(service, "_compile", side_effect=self.compile_valid) as compiler:
                result = self.wait(service, service.submit("asset.json", 1))
            self.assertEqual(result["status"], "succeeded", result)
            self.assertEqual(compiler.call_args.args[-2:], (False, cap))
            self.assertEqual(result["settings"], self.asset["settings"])
            self.assertEqual(read_json(service.root / "jobs" / result["job_id"] / "receipt.json")["settings"],
                             self.asset["settings"])
            results.append(result)
        self.assertEqual(len({r["build_identity"] for r in results}), 3)
        self.assertEqual(len({r["input_hashes"]["asset.json"] for r in results}), 3)
        self.assertTrue(all(r["outputs"] == results[0]["outputs"] for r in results))

    def test_old_documents_keep_output_bytes_and_receipt_shape(self):
        service = self.open()
        for settings in (None, {}, {"emit_lods": False}, {"emit_lods": True}):
            document = dict(self.asset)
            if settings is not None:
                document["settings"] = settings
            atomic_json(self.project / "asset.json", document)
            def compile_legacy(job_id, source, outputs, emit_lods, max_tris):
                self.assertIsNone(max_tris)
                self.assertEqual(emit_lods, bool(settings and settings.get("emit_lods")))
                (outputs / "asset.lmesh").write_bytes(triangle(65))
                if emit_lods:
                    (outputs / "asset.lod1.lmesh").write_bytes(triangle(32))
                    (outputs / "asset.lod2.lmesh").write_bytes(triangle(48))
            with self.subTest(settings=settings), patch.object(service, "_compile", side_effect=compile_legacy):
                result = self.wait(service, service.submit("asset.json", 1))
            self.assertEqual(result["status"], "succeeded", result)
            self.assertNotIn("settings", result)
            generation = service.root / "generations" / result["job_id"]
            for name, count in (("asset.lmesh", 65), ("asset.lod1.lmesh", 32), ("asset.lod2.lmesh", 48)):
                if name in result["outputs"]:
                    payload = triangle(count)
                    self.assertEqual((generation / name).read_bytes(), payload)
                    expected = mesh_info(payload)
                    expected.pop("joint_ids")
                    self.assertEqual(result["outputs"][name], {"sha256": digest(payload), **expected})
            self.assertNotIn("settings", service.generation(result["job_id"]))

    def test_lod_counts_enforced_only_with_max_tris_before_publication(self):
        service = self.open()
        previous = self.success(service)
        generation = service.root / "generations" / previous["job_id"]
        retained = {path.name: path.read_bytes() for path in generation.iterdir()}
        pointer = (service.root / "current.json").read_bytes()
        for cap in (None, 64):
            self.asset["settings"] = {"emit_lods": True}
            if cap is not None:
                self.asset["settings"]["max_tris"] = cap
            atomic_json(self.project / "asset.json", self.asset)
            for excessive in (None, "asset.lod1.lmesh", "asset.lod2.lmesh"):
                def compile_lods(job_id, source, outputs, emit_lods, max_tris):
                    self.assertTrue(emit_lods)
                    self.assertEqual(max_tris, cap)
                    (outputs / "asset.lmesh").write_bytes(triangle(64))
                    for name in ("asset.lod1.lmesh", "asset.lod2.lmesh"):
                        (outputs / name).write_bytes(triangle(65 if name == excessive else 64))
                with self.subTest(cap=cap, excessive=excessive), \
                        patch.object(service, "_compile", side_effect=compile_lods):
                    result = self.wait(service, service.submit("asset.json", 1))
                job = service.root / "jobs" / result["job_id"]
                self.assertEqual(read_json(job / "receipt.json"), result)
                if excessive is None or cap is None:
                    self.assertEqual(result["status"], "succeeded", result)
                    published = service.root / "generations" / result["job_id"]
                    for name in ("asset.lmesh", "asset.lod1.lmesh", "asset.lod2.lmesh"):
                        self.assertEqual((published / name).read_bytes(), triangle(65 if name == excessive else 64))
                    if cap is None:
                        self.assertNotIn("settings", result)
                        self.assertNotIn("settings", service.generation(result["job_id"]))
                    generation = published
                    retained = {path.name: path.read_bytes() for path in generation.iterdir()}
                    pointer = (service.root / "current.json").read_bytes()
                else:
                    self.assertEqual(result["status"], "failed", result)
                    self.assertEqual(result["findings"][0]["rule_id"], "output.lod_exceeded")
                    self.assertEqual(result["findings"][0]["field"], excessive)
                    self.assertEqual((service.root / "current.json").read_bytes(), pointer)
                    self.assertFalse((service.root / "generations" / result["job_id"]).exists())
                    self.assertFalse((job / "outputs").exists())
                    self.assertEqual((job / "source.glb").read_bytes(), (self.project / "triangle.glb").read_bytes())
                    self.assertEqual({path.name for path in (job / "inputs").iterdir()},
                                     set(result["input_hashes"].values()))
                    for name, expected in result["input_hashes"].items():
                        self.assertEqual((job / "inputs" / expected).read_bytes(), (self.project / name).read_bytes())
                self.assertEqual({path.name: path.read_bytes() for path in generation.iterdir()}, retained)
        self.assertEqual(service.generation(previous["job_id"])["outputs"], previous["outputs"])

    def test_prefab_max_tris_refused_before_compilation(self):
        service = self.open()
        self.success(service)
        pointer = (service.root / "current.json").read_bytes()
        self.asset.update(profile=PREFAB_PROFILE, settings={"max_tris": 64})
        atomic_json(self.project / "asset.json", self.asset)
        with self.assertRaises(Refusal) as caught:
            service.validate("asset.json")
        self.assertEqual(caught.exception.finding["rule_id"], "prefab.max_tris")
        with patch.object(service, "_compile") as compiler, \
                patch.object(service, "_compile_prefab") as prefab_compiler:
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertEqual(result["status"], "failed", result)
        self.assertEqual(result["findings"][0]["rule_id"], "prefab.max_tris")
        self.assertEqual(result["findings"][0]["field"], "settings.max_tris")
        compiler.assert_not_called()
        prefab_compiler.assert_not_called()
        self.assertEqual((service.root / "current.json").read_bytes(), pointer)

    def test_max_tris_capability_and_legacy_absence(self):
        service = self.open()
        self.assertIs(service.capabilities()["features"]["max_tris_setting"], True)
        features = dispatch(service, "capabilities", {})["features"]
        self.assertIs(features["max_tris_setting"], True)
        self.assertTrue(features["meshgen_script_pins"])
        self.assertTrue(features["meshgen_configuration"])
        class LegacyService:
            def capabilities(self):
                return {"schemas": [ASSET], "profiles": [PROFILE]}
        # Dispatch must not invent support for a service that lacks the field.
        legacy = dispatch(LegacyService(), "capabilities", {})
        self.assertFalse(legacy.get("features", {}).get("max_tris_setting", False))

    def test_producer_revision_guard_rejects_edits_before_extraction(self):
        service = self.open()
        self.success(service)
        pointer = service.current()
        self.asset["expected_dependency_hashes"] = {
            "source.blend": digest((self.project / "source.blend").read_bytes())}
        atomic_json(self.project / "asset.json", self.asset)
        (self.project / "source.blend").write_bytes(b"edit made before submission")
        with patch.object(service, "_compile") as compiler:
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertEqual(result["status"], "stale")
        self.assertEqual(service.current(), pointer)
        compiler.assert_not_called()

    def test_partial_and_malformed_outputs_preserve_previous(self):
        service = self.open()
        previous = self.success(service)
        pointer = service.current()
        for payload in (b"", b"LMSH", triangle()[:-1], triangle() + b"extra"):
            def compile_bad(job_id, source, outputs, emit_lods, max_tris=None):
                (outputs / "asset.lmesh").write_bytes(payload)
            with patch.object(service, "_compile", side_effect=compile_bad):
                result = self.wait(service, service.submit("asset.json", 1))
            self.assertEqual(result["status"], "failed")
            self.assertEqual(service.current(), pointer)
            self.assertEqual((service.root / "jobs" / result["job_id"] / "outputs" / "asset.lmesh").read_bytes(), payload)
        self.assertEqual(service.generation(previous["job_id"])["outputs"], previous["outputs"])

    def test_cancel_during_extraction_and_compilation(self):
        service = self.open()
        self.success(service)
        pointer = service.current()
        for phase in ("_snapshot", "_compile"):
            entered, release = threading.Event(), threading.Event()
            original = getattr(service, phase)
            def blocked(*args, **kwargs):
                entered.set()
                self.assertTrue(release.wait(HANG_GUARD_SECONDS))
                if phase == "_compile":
                    return self.compile_valid(*args, **kwargs)
                return original(*args, **kwargs)
            with patch.object(service, phase, side_effect=blocked):
                job = service.submit("asset.json", 1)
                self.assertTrue(entered.wait(HANG_GUARD_SECONDS))
                service.cancel(job["job_id"])
                release.set()
                result = self.wait(service, job)
            self.assertEqual(result["status"], "cancelled", result)
            self.assertEqual(service.current(), pointer)

    def test_source_revision_and_dependency_edits_during_compile_are_stale(self):
        service = self.open()
        self.success(service)
        pointer = service.current()
        for name in ("asset.json", "triangle.glb", "source.blend"):
            original = (self.project / name).read_bytes()
            def compile_edit(*args):
                self.compile_valid(*args)
                if name == "asset.json":
                    changed = {**self.asset, "revision": 2}
                    atomic_json(self.project / name, changed)
                elif name == "triangle.glb":
                    (self.project / name).write_bytes(glb({"asset": {"version": "2.0", "generator": "changed"}}))
                else:
                    (self.project / name).write_bytes(b"changed")
            with patch.object(service, "_compile", side_effect=compile_edit):
                result = self.wait(service, service.submit("asset.json", 1))
            self.assertEqual(result["status"], "stale", result)
            self.assertEqual(service.current(), pointer)
            (self.project / name).write_bytes(original)

    def test_tool_change_and_input_tampering_refuse_publication(self):
        service = self.open()
        self.success(service)
        pointer = service.current()
        for target in ("tool", "input"):
            original = (self.tools / "processor").read_bytes()
            def corrupt(job_id, source, outputs, emit_lods, max_tris=None):
                self.compile_valid(job_id, source, outputs, emit_lods, max_tris)
                (self.tools / "processor" if target == "tool" else source).write_bytes(b"changed")
            with patch.object(service, "_compile", side_effect=corrupt):
                result = self.wait(service, service.submit("asset.json", 1))
            self.assertEqual(result["status"], "failed", result)
            self.assertEqual(service.current(), pointer)
            (self.tools / "processor").write_bytes(original)

    def test_publication_io_failure_retains_pointer(self):
        service = self.open()
        self.success(service)
        pointer = service.current()
        write = service_module.atomic_json
        def fail_pointer(path, value):
            if Path(path).name == "current.json":
                raise OSError("injected atomic pointer failure")
            write(path, value)
        with patch.object(service, "_compile", side_effect=self.compile_valid), \
             patch.object(service_module, "atomic_json", side_effect=fail_pointer):
            result = self.wait(service, service.submit("asset.json", 1))
        self.assertEqual(result["status"], "failed")
        self.assertEqual(service.current(), pointer)

    def test_cancel_when_candidate_is_ready_to_publish(self):
        service = self.open()
        self.success(service)
        pointer = service.current()
        ready, release = threading.Event(), threading.Event()
        change = service._change
        def pause(job_id, **values):
            change(job_id, **values)
            if values.get("status") == "publishing":
                ready.set()
                self.assertTrue(release.wait(HANG_GUARD_SECONDS))
        with patch.object(service, "_change", side_effect=pause), \
             patch.object(service, "_compile", side_effect=self.compile_valid):
            job = service.submit("asset.json", 1)
            self.assertTrue(ready.wait(HANG_GUARD_SECONDS))
            service.cancel(job["job_id"])
            release.set()
            result = self.wait(service, job)
        self.assertEqual(result["status"], "cancelled")
        self.assertEqual(service.current(), pointer)

    def test_recovery_distinguishes_committed_and_orphaned_jobs(self):
        service = self.open()
        first = self.success(service)
        second = self.success(service)
        service.close()
        for job in (first, second):
            job["status"] = "publishing"
            atomic_json(service.root / "jobs" / job["job_id"] / "receipt.json", job)
        recovered = self.open()
        self.assertEqual(recovered.status(first["job_id"])["status"], "failed")
        self.assertEqual(recovered.status(second["job_id"])["status"], "succeeded")
        self.assertEqual(recovered.generation()["job_id"], second["job_id"])

    def recovery_directory(self, service, job_id, *, receipt=True):
        directory = service.root / "jobs" / job_id
        directory.mkdir()
        if receipt:
            atomic_json(directory / "receipt.json", {
                "schema": service_module.RECEIPT, "mode": "NATIVE",
                "job_id": job_id, "status": "compiling", "findings": []})
        (directory / "source.data").write_bytes(b"Preserved source")
        (directory / "outputs").mkdir()
        (directory / "outputs" / "partial.data").write_bytes(b"Partial output")
        return directory

    def test_quarantine_waits_for_windows_supervisor_directory_release(self):
        service = self.open()
        service.close()
        rename = Path.rename
        cases = ((5, False, False), (32, True, False), (33, True, True))
        for index, (code, receipt, replay) in enumerate(cases, 1):
            with self.subTest(winerror=code, receipt=receipt, replay=replay):
                directory = self.recovery_directory(service, f"{index:032x}", receipt=receipt)
                before = {path.relative_to(directory): path.read_bytes()
                          for path in directory.rglob("*") if path.is_file()}
                intent = service.root / "quarantine-pending.json"
                if replay:
                    container = service.root / "quarantine" / "20000101T000000Z"
                    container.mkdir(parents=True, exist_ok=True)
                    atomic_json(intent, {"job_id": directory.name, "container": container.name})
                error = PermissionError(errno.EACCES, "Supervisor still holds its working directory")
                error.winerror = code
                attempts, sleeps = [], []
                def move(path, target):
                    if same_path(path, directory):
                        attempts.append(target)
                        if len(attempts) <= 2:
                            if receipt:
                                self.assertEqual(read_json(intent)["job_id"], directory.name)
                            self.assertEqual({member.relative_to(directory): member.read_bytes()
                                              for member in directory.rglob("*") if member.is_file()}, before)
                            raise error
                    return rename(path, target)
                with patch.object(Path, "rename", move), \
                     patch.object(service_module.time, "monotonic", return_value=0), \
                     patch.object(service_module.time, "sleep", side_effect=sleeps.append):
                    recovered = self.open()
                self.assertEqual(len(attempts), 3)
                self.assertEqual(attempts, [attempts[0]] * 3)
                self.assertEqual(sleeps, [0.05, 0.05])
                archived = attempts[0]
                self.assertEqual({path.relative_to(archived): path.read_bytes()
                                  for path in archived.rglob("*") if path.is_file()}, before)
                self.assertFalse(intent.exists())
                if receipt:
                    self.assertEqual(recovered.status(directory.name)["status"], "failed")
                    self.assertEqual(recovered.status(directory.name)["findings"][0]["rule_id"],
                                     "job.orphaned")
                    self.assertEqual([path.name for path in directory.iterdir()], ["receipt.json"])
                else:
                    self.assertFalse(directory.exists())
                recovered.close()

    def test_quarantine_deadline_keeps_intent_and_releases_project_for_replay(self):
        service = self.open()
        service.close()
        directory = self.recovery_directory(service, "1" * 32)
        original = read_json(directory / "receipt.json")
        rename = Path.rename
        clock, sleeps = [100.0], []
        error = PermissionError(errno.EACCES, "Supervisor directory remains pinned")
        error.winerror = 32
        def move(path, target):
            if same_path(path, directory):
                raise error
            return rename(path, target)
        def sleep(delay):
            self.assertGreater(delay, 0)
            self.assertLessEqual(delay, 0.05)
            sleeps.append(delay)
            clock[0] += delay
        with patch.object(Path, "rename", move), \
             patch.object(service_module.time, "monotonic", side_effect=lambda: clock[0]), \
             patch.object(service_module.time, "sleep", side_effect=sleep):
            with self.assertRaises(OSError) as caught:
                self.open()
        self.assertIs(caught.exception, error)
        self.assertAlmostEqual(sum(sleeps), 10)
        self.assertEqual(read_json(directory / "receipt.json"), original)
        intent = read_json(service.root / "quarantine-pending.json")
        archived = service.root / "quarantine" / intent["container"] / directory.name
        self.assertFalse(archived.exists())
        recovered = self.open()
        self.assertEqual(recovered.status(directory.name)["status"], "failed")
        self.assertEqual(read_json(archived / "receipt.json"), original)
        self.assertEqual((archived / "outputs" / "partial.data").read_bytes(), b"Partial output")
        self.assertFalse((service.root / "quarantine-pending.json").exists())

    def test_quarantine_does_not_retry_other_errors(self):
        service = self.open()
        service.close()
        directory = self.recovery_directory(service, "1" * 32)
        original = read_json(directory / "receipt.json")
        rename = Path.rename
        for code in (None, 2, 80):
            with self.subTest(winerror=code):
                error = OSError(errno.EIO, "Unrelated rename failure")
                if code is not None:
                    error.winerror = code
                def move(path, target):
                    if same_path(path, directory):
                        raise error
                    return rename(path, target)
                with patch.object(Path, "rename", move), \
                     patch.object(service_module.time, "sleep") as sleep:
                    with self.assertRaises(OSError) as caught:
                        self.open()
                self.assertIs(caught.exception, error)
                sleep.assert_not_called()
                self.assertEqual(read_json(directory / "receipt.json"), original)
        self.assertEqual(self.open().status(directory.name)["status"], "failed")

    def test_quarantine_moves_share_one_recovery_deadline(self):
        service = self.open()
        service.close()
        directories = {self.recovery_directory(service, digit * 32) for digit in ("1", "2")}
        rename = Path.rename
        clock, sleeps, moved = [0.0], [], []
        error = PermissionError(errno.EACCES, "Supervisor directory remains pinned")
        error.winerror = 32
        def move(path, target):
            if any(same_path(path, directory) for directory in directories):
                if not moved and clock[0] >= 6:
                    moved.append((path, target))
                else:
                    raise error
            return rename(path, target)
        def sleep(delay):
            sleeps.append(delay)
            clock[0] += delay
        with patch.object(Path, "rename", move), \
             patch.object(service_module.time, "monotonic", side_effect=lambda: clock[0]), \
             patch.object(service_module.time, "sleep", side_effect=sleep):
            with self.assertRaises(OSError) as caught:
                self.open()
        self.assertIs(caught.exception, error)
        self.assertAlmostEqual(sum(sleeps), 10)
        self.assertEqual(len(moved), 1)
        self.assertEqual(read_json(moved[0][1] / "receipt.json")["status"], "compiling")
        self.assertEqual(read_json(moved[0][0] / "receipt.json")["status"], "failed")
        pending = read_json(service.root / "quarantine-pending.json")
        self.assertNotEqual(pending["job_id"], moved[0][0].name)
        recovered = self.open()
        for directory in directories:
            self.assertEqual(recovered.status(directory.name)["status"], "failed")

    def test_recovery_quarantines_stale_jobs_only_after_lock_acquisition(self):
        backend = FileLockBackend()
        def project_lock(project, lockfile):
            return ProjectLock(project, lockfile, backend=backend)
        with patch.object(service_module, "ProjectLock", side_effect=project_lock):
            service = self.open()
            committed = self.success(service)
            pointer = (service.root / "current.json").read_bytes()
            generation = service.generation()
            missing = service.root / "jobs" / ("1" * 32)
            interrupted = service.root / "jobs" / ("2" * 32)
            for directory in (missing, interrupted):
                directory.mkdir()
                (directory / "source.data").write_bytes(b"Preserve this user data")
                (directory / "outputs").mkdir()
                (directory / "outputs" / "partial.data").write_bytes(b"Unfinished output")
            original = {**committed, "job_id": interrupted.name, "status": "compiling"}
            atomic_json(interrupted / "receipt.json", original)
            before = {directory.name: {path.relative_to(directory): path.read_bytes()
                      for path in directory.rglob("*") if path.is_file()}
                      for directory in (missing, interrupted)}
            with self.assertRaises(Refusal) as caught:
                self.open()
            self.assertEqual(caught.exception.finding["rule_id"], "session.busy")
            self.assertFalse((service.root / "quarantine").exists())
            self.assertTrue(missing.is_dir())
            self.assertEqual(read_json(interrupted / "receipt.json"), original)
            service.close()
            recovered = self.open()
            quarantined = list((service.root / "quarantine").iterdir())
            self.assertEqual(len(quarantined), 1)
            self.assertRegex(quarantined[0].name, r"^[0-9]{8}T[0-9]{6}Z(?:-[0-9]+)?$")
            self.assertEqual({path.name for path in quarantined[0].iterdir()}, set(before))
            for directory in quarantined[0].iterdir():
                self.assertEqual({path.relative_to(directory): path.read_bytes()
                                  for path in directory.rglob("*") if path.is_file()},
                                 before[directory.name])
            self.assertFalse(missing.exists())
            self.assertEqual([path.name for path in interrupted.iterdir()], ["receipt.json"])
            self.assertEqual(recovered.status(interrupted.name)["status"], "failed")
            self.assertEqual(recovered.status(interrupted.name)["findings"][0]["rule_id"], "job.orphaned")
            self.assertEqual(recovered.status(committed["job_id"]), committed)
            self.assertEqual((service.root / "current.json").read_bytes(), pointer)
            self.assertEqual(recovered.generation(), generation)
            recovered.close()
            reopened = self.open()
            self.assertEqual(reopened.status(interrupted.name)["status"], "failed")
            self.assertEqual(list((reopened.root / "quarantine").iterdir()), quarantined)

    def test_recovery_preserves_empty_and_populated_quarantine_collisions(self):
        service = self.open()
        service.close()
        quarantine = service.root / "quarantine"
        quarantine.mkdir()
        stamp = "20000101T000000Z"
        empty = quarantine / stamp
        populated = quarantine / f"{stamp}-1"
        empty.mkdir()
        populated.mkdir()
        (populated / "nested").mkdir()
        canary = populated / "nested" / "source.data"
        canary.write_bytes(b"Preserve existing quarantine data")
        entries = [empty, populated, *populated.rglob("*")]
        before = {path: path.stat() for path in entries}
        stale = [service.root / "jobs" / (digit * 32) for digit in ("1", "2")]
        for directory in stale:
            directory.mkdir()
            (directory / "source.data").write_bytes(directory.name.encode())
        with patch.object(service_module.time, "strftime", return_value=stamp):
            recovered = self.open()
            container = quarantine / f"{stamp}-2"
            self.assertEqual(set(quarantine.iterdir()), {empty, populated, container})
            self.assertEqual({path.name for path in container.iterdir()},
                             {path.name for path in stale})
            for directory in stale:
                self.assertFalse(directory.exists())
                self.assertEqual((container / directory.name / "source.data").read_bytes(),
                                 directory.name.encode())
            self.assertEqual(list((recovered.root / "jobs").iterdir()), [])
            recovered.close()
            # Another pass in the same second must allocate its own container.
            later = service.root / "jobs" / ("3" * 32)
            later.mkdir()
            (later / "source.data").write_bytes(b"Later recovery")
            reopened = self.open()
            fresh = quarantine / f"{stamp}-3"
            self.assertEqual(set(quarantine.iterdir()), {empty, populated, container, fresh})
            self.assertEqual([path.name for path in fresh.iterdir()], [later.name])
            self.assertEqual((fresh / later.name / "source.data").read_bytes(), b"Later recovery")
            self.assertEqual(list((reopened.root / "jobs").iterdir()), [])
        for path, info in before.items():
            with self.subTest(path=path.relative_to(quarantine)):
                after = path.stat()
                self.assertEqual((after.st_dev, after.st_ino, after.st_mtime_ns),
                                 (info.st_dev, info.st_ino, info.st_mtime_ns))
        self.assertEqual(list(empty.iterdir()), [])
        self.assertEqual(set(populated.rglob("*")), {populated / "nested", canary})
        self.assertEqual(canary.read_bytes(), b"Preserve existing quarantine data")
        for directory in stale:
            self.assertEqual((container / directory.name / "source.data").read_bytes(),
                             directory.name.encode())

    def test_quarantine_transition_resumes_after_each_io_failure(self):
        service = self.open()
        service.close()
        write = service_module.atomic_json
        rename, mkdir, unlink = Path.rename, Path.mkdir, Path.unlink
        phases = ("intent_before", "intent_after", "move_before", "move_after",
                  "mkdir_before", "mkdir_after", "save_during", "save_after",
                  "intent_remove_before", "intent_remove_after")
        for index, phase in enumerate(phases, 1):
            with self.subTest(phase=phase):
                job_id = f"{index:032x}"
                directory = service.root / "jobs" / job_id
                directory.mkdir()
                original = {"schema": service_module.RECEIPT, "mode": "NATIVE",
                            "job_id": job_id, "status": "compiling", "findings": []}
                write(directory / "receipt.json", original)
                (directory / "source.data").write_bytes(b"Preserved source")
                (directory / "outputs").mkdir()
                (directory / "outputs" / "partial.data").write_bytes(b"Partial output")
                before = {path.relative_to(directory): path.read_bytes()
                          for path in directory.rglob("*") if path.is_file()}
                intent = service.root / "quarantine-pending.json"
                error = OSError("Injected quarantine failure")

                def save(path, value):
                    if same_path(path, intent) and phase == "intent_before":
                        raise error
                    if same_path(path, directory / "receipt.json") and phase == "save_during":
                        # Fail after writing and flushing the complete temporary receipt.
                        with patch("os.fsync", side_effect=error):
                            write(path, value)
                    write(path, value)
                    if ((same_path(path, intent) and phase == "intent_after")
                            or (same_path(path, directory / "receipt.json") and phase == "save_after")):
                        raise error

                def move(path, target):
                    if same_path(path, directory) and phase == "move_before":
                        raise error
                    result = rename(path, target)
                    if same_path(path, directory) and phase == "move_after":
                        raise error
                    return result

                def create(path, *args, **kwargs):
                    recreating = same_path(path, directory) and kwargs.get("exist_ok") is True
                    if recreating and phase == "mkdir_before":
                        raise error
                    result = mkdir(path, *args, **kwargs)
                    if recreating and phase == "mkdir_after":
                        raise error
                    return result

                def remove(path, *args, **kwargs):
                    if same_path(path, intent) and phase == "intent_remove_before":
                        raise error
                    result = unlink(path, *args, **kwargs)
                    if same_path(path, intent) and phase == "intent_remove_after":
                        raise error
                    return result

                with patch.object(service_module, "atomic_json", side_effect=save), \
                     patch.object(Path, "rename", move), \
                     patch.object(Path, "mkdir", create), \
                     patch.object(Path, "unlink", remove):
                    with self.assertRaisesRegex(OSError, "Injected quarantine failure"):
                        self.open()

                recovered = self.open()
                result = recovered.status(job_id)
                self.assertEqual(result, {**original, "status": "failed", "findings": [
                    service_module.Refusal("job.orphaned",
                        "Service exited before publication; submit a new build.").finding]})
                self.assertEqual(read_json(directory / "receipt.json"), result)
                self.assertEqual([path.name for path in directory.iterdir()], ["receipt.json"])
                evidence = list((service.root / "quarantine").glob(f"*/{job_id}"))
                self.assertEqual(len(evidence), 1)
                self.assertEqual({path.relative_to(evidence[0]): path.read_bytes()
                                  for path in evidence[0].rglob("*") if path.is_file()}, before)
                self.assertFalse(intent.exists())
                recovered.close()
                reopened = self.open()
                self.assertEqual(reopened.status(job_id), result)
                self.assertEqual(list((service.root / "quarantine").glob(f"*/{job_id}")), evidence)
                reopened.close()

    def test_quarantine_replay_keeps_intent_across_repeated_save_failures(self):
        service = self.open()
        service.close()
        directory = service.root / "jobs" / ("1" * 32)
        directory.mkdir()
        original = {"schema": service_module.RECEIPT, "mode": "NATIVE",
                    "job_id": directory.name, "status": "compiling", "findings": []}
        atomic_json(directory / "receipt.json", original)
        (directory / "source.data").write_bytes(b"Preserve this evidence")
        write = service_module.atomic_json

        def fail_save(path, value):
            if same_path(path, directory / "receipt.json"):
                raise OSError("Injected receipt failure")
            write(path, value)

        with patch.object(service_module, "atomic_json", side_effect=fail_save):
            for _ in range(3):
                with self.assertRaisesRegex(OSError, "Injected receipt failure"):
                    self.open()
                intent = read_json(service.root / "quarantine-pending.json")
                archived = service.root / "quarantine" / intent["container"] / directory.name
                self.assertEqual(read_json(archived / "receipt.json"), original)
                self.assertEqual((archived / "source.data").read_bytes(), b"Preserve this evidence")
                self.assertEqual(list((service.root / "quarantine").iterdir()), [archived.parent])
        # A pending transition must not bypass exclusive project ownership.
        with_owner = ProjectLock(self.project, service.root / "session.lock")
        try:
            with self.assertRaises(Refusal) as caught:
                self.open()
            self.assertEqual(caught.exception.finding["rule_id"], "session.busy")
            self.assertEqual(read_json(service.root / "quarantine-pending.json"), intent)
            self.assertFalse((directory / "receipt.json").exists())
        finally:
            with_owner.close()
        recovered = self.open()
        self.assertEqual(recovered.status(directory.name)["status"], "failed")
        self.assertEqual(read_json(archived / "receipt.json"), original)
        self.assertFalse((service.root / "quarantine-pending.json").exists())

    def test_quarantine_replay_refuses_invalid_intent_without_moving_source(self):
        service = self.open()
        service.close()
        directory = service.root / "jobs" / ("1" * 32)
        directory.mkdir()
        original = {"schema": service_module.RECEIPT, "mode": "NATIVE",
                    "job_id": directory.name, "status": "compiling", "findings": []}
        atomic_json(directory / "receipt.json", original)
        intent = service.root / "quarantine-pending.json"
        invalid = ([], {}, {"job_id": "../outside", "container": "20000101T000000Z"},
                   {"job_id": directory.name, "container": "../outside"},
                   {"job_id": directory.name, "container": 1})
        for transition in invalid:
            with self.subTest(transition=transition):
                atomic_json(intent, transition)
                with self.assertRaises(Refusal) as caught:
                    self.open()
                self.assertEqual(caught.exception.finding["rule_id"], "state.invalid")
                self.assertEqual(read_json(intent), transition)
                self.assertEqual(read_json(directory / "receipt.json"), original)
                self.assertFalse((service.root / "quarantine").exists())
        intent.unlink()
        self.assertEqual(self.open().status(directory.name)["status"], "failed")

    def test_recovery_reclaims_receiptless_jobs_before_retained_limit(self):
        service = self.open()
        service.close()
        for index in range(257):
            (service.root / "jobs" / f"{index:032x}").mkdir()
        recovered = self.open()
        self.assertEqual(list((service.root / "jobs").iterdir()), [])
        containers = list((service.root / "quarantine").iterdir())
        self.assertEqual(len(containers), 1)
        self.assertEqual({path.name for path in containers[0].iterdir()},
                         {f"{index:032x}" for index in range(257)})
        self.success(recovered)

    def test_recovery_refuses_linked_quarantine_and_preserves_stale_job(self):
        service = self.open()
        service.close()
        stale = service.root / "jobs" / ("1" * 32)
        stale.mkdir()
        (stale / "source.data").write_bytes(b"Keep")
        outside = self.root / "outside"
        outside.mkdir()
        (outside / "canary").write_bytes(b"Untouched")
        try:
            (service.root / "quarantine").symlink_to(outside, target_is_directory=True)
        except OSError as error:
            self.skipTest(f"Directory symlink capability unavailable: {error}")
        with self.assertRaises(Refusal) as caught:
            self.open()
        self.assertEqual(caught.exception.finding["rule_id"], "path.symlink")
        self.assertEqual((stale / "source.data").read_bytes(), b"Keep")
        self.assertEqual([path.name for path in outside.iterdir()], ["canary"])
        self.assertEqual((outside / "canary").read_bytes(), b"Untouched")
        quarantine = service.root / "quarantine"
        (quarantine.rmdir if os.name == "nt" else quarantine.unlink)()
        self.open()

    def test_close_surfaces_lock_release_error_and_retries_after_shutdown(self):
        backend = FileLockBackend()
        def project_lock(project, lockfile):
            return ProjectLock(project, lockfile, backend=backend)
        with patch.object(service_module, "ProjectLock", side_effect=project_lock):
            service = self.open()
            backend.release_error = OSError("Injected unlock failure")
            try:
                with self.assertRaisesRegex(OSError, "Injected unlock failure"):
                    service.close()
                self.assertTrue(service.closed)
                self.assertFalse(service.project_lock.closed)
                with self.assertRaises(Refusal) as caught:
                    self.open()
                self.assertEqual(caught.exception.finding["rule_id"], "session.busy")
            finally:
                backend.release_error = None
            service.close()
            service.close()
            self.assertEqual(len(backend.release_threads), 1)
            self.open()

    def test_exclusive_project_lock_and_cleanup(self):
        first = self.open()
        with self.assertRaises(Refusal) as refusal:
            BuildService(self.project, self.toolchain)
        self.assertEqual(refusal.exception.finding["rule_id"], "session.busy")
        first.close()
        self.open()

    def test_unknown_contracts_and_unsafe_paths_never_compile(self):
        service = self.open()
        changes = [{"schema": "future"}, {"profile": "future"}, {"components": []},
                   {"required_schemas": ["future"]}, {"settings": {"shell": "anything"}},
                   {"source": "../escape.glb"}, {"source": "C:/escape.glb"},
                   {"dependencies": [".luminumbra-author/current.json"]}]
        for changeset in changes:
            atomic_json(self.project / "asset.json", {**self.asset, **changeset})
            with patch.object(service, "_compile") as compiler:
                result = self.wait(service, service.submit("asset.json", 1))
            self.assertEqual(result["status"], "failed", result)
            compiler.assert_not_called()
        with self.assertRaises(Refusal):
            dispatch(service, "preview.open", {})

    def test_corrupt_retained_generation_is_detected(self):
        service = self.open()
        job = self.success(service)
        output = service.root / "generations" / job["job_id"] / "asset.lmesh"
        output.write_bytes(b"corrupt")
        with self.assertRaises(Refusal):
            service.generation(job["job_id"])

    def test_installed_archive_runs_without_source_import_path_and_reports_errors(self):
        archive = package_build(self.root / "luminumbra-author")
        with zipfile.ZipFile(archive) as package:
            self.assertIn(b"MIT License", package.read("LICENSE"))
        env = os.environ.copy()
        env.pop("PYTHONPATH", None)
        command = [sys.executable, str(archive), "--project", str(self.project), "--toolchain", str(self.toolchain)]
        result = subprocess.run(command + ["capabilities"], cwd=self.root, env=env,
                                capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
        self.assertEqual(result.returncode, 0, result.stderr)
        capabilities = json.loads(result.stdout)["result"]
        self.assertTrue(capabilities["engine_compilation"])
        self.assertIs(capabilities["features"]["max_tris_setting"], True)
        for settings in (None, {"max_tris": 64}, {"max_tris": 1_000_000}, {"max_tris": True}):
            document = dict(self.asset)
            if settings is not None:
                document["settings"] = settings
            atomic_json(self.project / "asset.json", document)
            result = subprocess.run(command + ["validate", "asset.json"], cwd=self.root, env=env,
                                    capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
            with self.subTest(settings=settings):
                self.assertEqual(result.returncode, 1 if settings == {"max_tris": True} else 0, result.stderr)
                if result.returncode:
                    self.assertEqual(json.loads(result.stdout)["findings"][0]["rule_id"], "settings.invalid")
        result = subprocess.run(command + ["validate", "missing.json"], cwd=self.root, env=env,
                                capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
        self.assertEqual(result.returncode, 1)
        self.assertFalse(json.loads(result.stdout)["ok"])

    def test_authenticated_pipe_refuses_bad_token_and_unknown_operation(self):
        archive = package_build(self.root / "luminumbra-author")
        token = "test-only-session-token-0123456789abcdef"
        requests = [
            {"id": 1, "token": "invalid", "op": "capabilities", "params": {}},
            {"id": 2, "token": token, "op": "capabilities", "params": {}},
            {"id": 3, "token": token, "op": "preview.open", "params": {}},
        ]
        command = [sys.executable, str(archive), "--project", str(self.project),
                   "--toolchain", str(self.toolchain), "serve"]
        result = subprocess.run(command, input="\n".join(json.dumps(r) for r in requests) + "\n",
                                env={**os.environ, "LUMINUMBRA_AUTHOR_TOKEN": token},
                                capture_output=True, text=True, encoding="utf-8", errors="strict", timeout=HANG_GUARD_SECONDS)
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual([r["ok"] for r in rows], [False, True, False])
        self.assertEqual(rows[0]["findings"][0]["rule_id"], "session.unauthorized")
        self.assertIs(rows[1]["result"]["features"]["max_tris_setting"], True)
        self.assertEqual(rows[2]["findings"][0]["rule_id"], "operation.unsupported")


class Formats(unittest.TestCase):
    def test_static_kit_material_extent_and_bounds(self):
        geometry = b"LMS4" + triangle()[4:]
        def material(mode=2, intensity=3):
            return struct.pack("<I9f", mode, 1, 0, 1, .5, .5, 1, .25, 0, intensity)

        self.assertEqual(mesh_info(geometry + material())["format"], "LMS4")
        for tail in (b"", material() + b"x", material(3), material(1, 9), material(0, float("nan"))):
            with self.assertRaises(Refusal):
                mesh_info(geometry + tail)

    def test_lms4_glass_trailer_is_bounded_and_exact(self):
        mesh = b"LMS4" + triangle()[4:] + struct.pack("<I9f", 2, 1, 1, 1, 1, .5, 0, 0, 0, 0)
        def glass(ior=1.5, distance=1, width=.25):
            return struct.pack("<4s8f5I", b"GLS1", .8, ior, width, distance, .1, 1, 1, .4, 0, 0, 0, 1, 0)

        self.assertEqual(mesh_info(mesh + glass())["format"], "LMS4")
        bindings = struct.pack("<4s3I", b"KTX1", 5, 3, 4)
        for optics in (b"", glass()):
            self.assertEqual(mesh_info(mesh + bindings + optics)["format"], "LMS4")
            for bad in (bindings[:-1], b"BAD!" + bindings[4:], bindings[:8] + bytes(8),
                        struct.pack("<4s3I", b"KTX1", 5, 4, 0),
                        struct.pack("<4s3I", b"KTX1", 5, 1, 5)):
                with self.assertRaises(Refusal):
                    mesh_info(mesh + bad + optics)
        for tail in (glass()[:-1], glass() + b"x", glass(ior=.5), glass(distance=-1),
                     glass(width=3), glass(width=float("nan")), b"GLS2" + glass()[4:]):
            with self.assertRaises(Refusal):
                mesh_info(mesh + tail)

    def test_known_mesh_and_invalid_extents_indices_attributes(self):
        expected = triangle()
        self.assertEqual(mesh_info(expected)["vertices"], 3)
        for data in (expected[:size] for size in range(len(expected))):
            with self.assertRaises(Refusal):
                mesh_info(data)
        for offset, value in ((4, 0xffffffff), (124, 3), (28, 0x7fc00000)):
            data = bytearray(expected)
            struct.pack_into("<I", data, offset, value)
            with self.assertRaises(Refusal):
                mesh_info(data)

    def test_baked_wear_mesh_adds_four_bytes_per_vertex_and_nothing_else(self):
        plain = triangle()
        baked = b"LMS3" + plain[4:] + bytes((255, 0, 255, 128)) * 3
        self.assertEqual(mesh_info(baked)["format"], "LMS3")
        self.assertEqual(mesh_info(baked)["vertices"], 3)
        self.assertEqual(mesh_info(baked)["triangles"], 1)
        for data in (baked[:-1], baked + b"x", plain.replace(b"LMSH", b"LMS3", 1)):
            with self.assertRaises(Refusal):
                mesh_info(data)

    def test_glb_external_required_metadata_and_invalid_chunks(self):
        validate_glb(glb())
        for document in ({"asset": []}, {"asset": {"version": "3.0"}},
                         {"asset": {"version": "2.0"}, "buffers": [{"uri": "../escape.bin"}]},
                         {"asset": {"version": "2.0"}, "extensionsRequired": ["unknown"]},
                         {"asset": {"version": "2.0"}, "extras": {"luminumbra": {"schema": "future", "required": True}}},
                         {"asset": {"version": "2.0"}, "extras": {"luminumbra.schema": "unknown"}}):
            with self.assertRaises(Refusal):
                validate_glb(glb(document))
        for data in (glb()[:-1], glb() + b"more", b"not a GLB snapshot"):
            with self.assertRaises(Refusal):
                validate_glb(data)

    def test_clip_schema_interpolation_and_skeleton_binding(self):
        # One root translation track, STEP, independently encoded.
        data = struct.pack("<4sIIf5I8f", b"LANM", 2, 1, 1, 42, 0, 2, 3, 1,
                           0, 1, 0, 0, 0, 0, 2, 0)
        self.assertEqual(clip_info(data, [42])["interpolation_modes"], [1])
        for bad in (data[:-1], data + b"extra"):
            with self.assertRaises(Refusal):
                clip_info(bad, [42])
        with self.assertRaises(Refusal):
            clip_info(data, [43])
        for offset, value in ((4, 3), (32, 999), (40, 0)):
            bad = bytearray(data)
            struct.pack_into("<I", bad, offset, value)
            with self.assertRaises(Refusal):
                clip_info(bad, [42])


class Supervisor(unittest.TestCase):
    def setUp(self):
        # Platform simulations belong to the subject module. Mutating the
        # shared os/sys/threading modules also changes pathlib and live workers.
        for name in ('os', 'sys', 'signal', 'threading', 'subprocess'):
            context = patch.object(process_module, name,
                                   SimpleNamespace(**vars(getattr(process_module, name))))
            context.start()
            self.addCleanup(context.stop)

    def test_thread_setup_failure_closes_and_reaps_compiler_on_both_platforms(self):
        for host in ("nt", "posix"):
            for phase in ("construct", "watcher_start", "reader_start"):
                with self.subTest(host=host, phase=phase):
                    failure = RuntimeError("Injected thread setup failure")
                    worker = Mock()
                    worker.poll.return_value = None
                    watcher, reader = Mock(), Mock()
                    if phase != "construct":
                        (watcher if phase == "watcher_start" else reader).start.side_effect = failure
                    with patch.object(process_module.os, "name", host), \
                         patch.object(process_module.sys, "platform", "win32" if host == "nt" else "linux"), \
                         patch.object(process_module.signal, "SIGKILL", 9, create=True), \
                         patch.object(process_module.os, "killpg", create=True) as kill_group, \
                         patch.object(process_module.subprocess, "Popen", return_value=worker) as spawn, \
                         patch.object(process_module.threading, "Thread",
                                      side_effect=failure if phase == "construct" else [watcher, reader]):
                        with self.assertRaises(RuntimeError) as caught:
                            process_module.supervise(["unused"], "unused.json", 1)
                    self.assertIs(caught.exception, failure)
                    if phase == "construct":
                        spawn.assert_not_called()
                    else:
                        worker.wait.assert_called_once_with(timeout=5)
                        worker.stdout.close.assert_called_once_with()
                        if host == "nt":
                            worker.kill.assert_called_once_with()
                            kill_group.assert_not_called()
                        else:
                            kill_group.assert_called_once_with(worker.pid, 9)
                    reader.join.assert_not_called()

    def test_thread_start_error_survives_all_compiler_cleanup_failures(self):
        failure = RuntimeError("Injected watcher start failure")
        worker, watcher = Mock(), Mock()
        worker.poll.return_value = None
        watcher.start.side_effect = failure
        for action in (worker.kill, worker.wait, worker.stdout.close):
            action.side_effect = OSError("Injected compiler cleanup failure")
        with patch.object(process_module.os, "name", "nt"), \
             patch.object(process_module.sys, "platform", "win32"), \
             patch.object(process_module.subprocess, "Popen", return_value=worker), \
             patch.object(process_module.threading, "Thread", return_value=watcher):
            with self.assertRaises(RuntimeError) as caught:
                process_module.supervise(["unused"], "unused.json", 1)
        self.assertIs(caught.exception, failure)
        worker.kill.assert_called_once_with()
        worker.wait.assert_called_once_with(timeout=5)
        worker.stdout.close.assert_called_once_with()

    def test_supervisor_cleanup_failure_still_reaps_joins_and_closes(self):
        for phase in ("kill", "wait", "join", "close"):
            with self.subTest(phase=phase):
                failure = OSError("Injected compiler cleanup failure")
                worker, watcher, reader = Mock(), Mock(), Mock()
                worker.poll.return_value = None
                worker.wait.side_effect = [0, failure if phase == "wait" else 0]
                if phase != "wait":
                    {"kill": worker.kill, "join": reader.join,
                     "close": worker.stdout.close}[phase].side_effect = failure
                with patch.object(process_module.os, "name", "nt"), \
                     patch.object(process_module.sys, "platform", "win32"), \
                     patch.object(process_module.subprocess, "Popen", return_value=worker), \
                     patch.object(process_module.threading, "Thread", side_effect=[watcher, reader]), \
                     patch.object(process_module, "atomic_json") as publish:
                    with self.assertRaises(OSError) as caught:
                        process_module.supervise(["unused"], "unused.json", 1)
                self.assertIs(caught.exception, failure)
                self.assertEqual(worker.wait.call_count, 2)
                self.assertEqual(worker.wait.call_args.kwargs, {"timeout": 5})
                reader.join.assert_called_once_with(timeout=5)
                worker.stdout.close.assert_called_once_with()
                publish.assert_not_called()

    def test_owned_worker_event_setup_failure_precedes_spawn_on_both_platforms(self):
        for host in ("nt", "posix"):
            with self.subTest(host=host):
                failure = RuntimeError("Injected event setup failure")
                with patch.object(process_module.os, "name", host), \
                     patch.object(process_module.sys, "platform", "win32" if host == "nt" else "linux"), \
                     patch.object(process_module, "_require_pidfds"), \
                     patch.object(process_module, "_owned_command", return_value=(["unused"], 11, 12)) as command, \
                     patch.object(process_module.os, "close"), \
                     patch.object(process_module.subprocess, "Popen") as spawn, \
                     patch.object(process_module.threading, "Event", side_effect=failure):
                    with self.assertRaises(RuntimeError) as caught:
                        process_module.run_owned(["unused"], b"", timeout=HANG_GUARD_SECONDS, cancel=Mock())
                self.assertIs(caught.exception, failure)
                spawn.assert_not_called()
                command.assert_not_called()

    def test_owned_worker_control_close_failure_still_kills_reaps_and_closes(self):
        failure = OSError("Injected control close failure")
        worker = Mock()
        closed = []

        def close(fd):
            closed.append(fd)
            if fd == 11:
                raise failure

        with patch.object(process_module.os, "name", "posix"), \
             patch.object(process_module.sys, "platform", "linux"), \
             patch.object(process_module, "_require_pidfds"), \
             patch.object(process_module, "_owned_command", return_value=(["unused"], 11, 12)), \
             patch.object(process_module.os, "close", side_effect=close), \
             patch.object(process_module.subprocess, "Popen", return_value=worker), \
             patch.object(process_module, "ProcessTree") as tree:
            with self.assertRaises(OSError) as caught:
                process_module.run_owned(["unused"], b"", timeout=HANG_GUARD_SECONDS)
        self.assertIs(caught.exception, failure)
        self.assertEqual(closed, [11, 12])
        tree.assert_not_called()
        worker.kill.assert_called_once_with()
        worker.wait.assert_called_once()
        for stream in (worker.stdin, worker.stdout, worker.stderr):
            stream.close.assert_called_once_with()

    def test_host_simulations_supply_apis_unavailable_on_windows(self):
        # Use module-local copies so the runner keeps its real filesystem host.
        host_os = SimpleNamespace(**vars(process_module.os))
        host_os.name = "nt"
        for name in ("killpg", "getpgrp", "waitpid", "WNOHANG", "pidfd_open"):
            host_os.__dict__.pop(name, None)
        host_signal = SimpleNamespace(**vars(process_module.signal))
        for name in ("SIGKILL", "pidfd_send_signal"):
            host_signal.__dict__.pop(name, None)
        host_sys = SimpleNamespace(**vars(process_module.sys))
        host_sys.platform = "win32"
        with patch.object(process_module, "os", host_os), \
             patch.object(process_module, "signal", host_signal), \
             patch.object(process_module, "sys", host_sys):
            self.test_thread_setup_failure_closes_and_reaps_compiler_on_both_platforms()
            self.test_owned_worker_event_setup_failure_precedes_spawn_on_both_platforms()
            self.test_owned_worker_control_close_failure_still_kills_reaps_and_closes()
            self.test_thread_start_error_survives_all_compiler_cleanup_failures()
            self.test_supervisor_cleanup_failure_still_reaps_joins_and_closes()

    def run_child(self, script, timeout=HANG_GUARD_SECONDS, cancel=False):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            output = root / "result.json"
            ready = root / "compiler-ready"
            fixture = ("from pathlib import Path; Path(" + repr(str(ready)) + ").touch(); " + script)
            # Trigger TimeoutExpired only after the real compiler has entered
            # the fixture. Startup throughput cannot consume a 100 ms budget.
            bootstrap = f"""import subprocess,sys,time
from pathlib import Path
sys.path.insert(0,sys.argv[1])
from luminumbra_author import process
original = subprocess.Popen
class Child(original):
    def wait(self, timeout=None):
        if sys.argv[4] == 'expire' and timeout == .1:
            until = time.monotonic()+{HANG_GUARD_SECONDS}
            while not Path(sys.argv[3]).exists():
                if time.monotonic() >= until:
                    raise AssertionError('Compiler readiness was not observed')
                time.sleep(.005)
            raise subprocess.TimeoutExpired(self.args, timeout)
        return super().wait(timeout=timeout)
process.subprocess.Popen = Child
process.supervise([sys.executable,'-I','-B','-c',sys.argv[5]],sys.argv[2],float(sys.argv[6]))
"""
            command = [sys.executable, "-I", "-B", "-c", bootstrap,
                       str(Path(__file__).resolve().parents[1]), str(output), str(ready),
                       "expire" if timeout == .1 else "normal", fixture, str(timeout)]
            child = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, close_fds=True)
            try:
                if cancel:
                    until = time.monotonic() + HANG_GUARD_SECONDS
                    while not ready.exists():
                        self.assertLess(time.monotonic(), until, "Compiler did not enter fixture")
                        time.sleep(.005)
                    child.stdin.close()
                child.wait(timeout=HANG_GUARD_SECONDS)
                self.assertEqual(child.returncode, 0, child.stderr.read().decode())
                return read_json(output)
            finally:
                with ExitStack() as cleanup:
                    if os.name == 'nt': cleanup.callback(child._handle.Close)
                    cleanup.callback(child.stderr.close)
                    cleanup.callback(child.stdout.close)
                    try:
                        # EOF lets the supervisor reap its compiler before the
                        # owner itself exits, including on an assertion failure.
                        child.stdin.close()
                    finally:
                        if child.poll() is None:
                            try:
                                child.wait(timeout=HANG_GUARD_SECONDS)
                            except subprocess.TimeoutExpired:
                                child.kill()
                                child.wait(timeout=HANG_GUARD_SECONDS)

    def test_logs_are_drained_and_bounded(self):
        result = self.run_child("print('x' * 200000)")
        self.assertEqual(result["returncode"], 0)
        self.assertEqual(len(result["log"]), 65536)
        self.assertTrue(result["log_truncated"])
        self.assertGreater(result["log_bytes"], 200000)

    def test_timeout_kills_compiler(self):
        result = self.run_child("import time; time.sleep(60)", timeout=0.1)  # short-wait: the child sleeps 60 s and must be killed at the 0.1 s timeout under test
        self.assertTrue(result["timed_out"])
        self.assertNotEqual(result["returncode"], 0)

    def test_parent_pipe_closure_kills_compiler(self):
        result = self.run_child("import time; time.sleep(60)", cancel=True)
        self.assertTrue(result["cancelled"])
        self.assertNotEqual(result["returncode"], 0)


if __name__ == "__main__":
    unittest.main()
